# NeoCore host bridge

`NeoCoreC.h` exposes checked `.nc` compilation and the shared-program,
independent-instance runtime to C and C#. It uses opaque owned handles and an
ABI version handshake. The backend remains C++11; the consumer header is C99.

C ABI 10 adds [`NcOptionsExportSchema`](#export-a-host-schema). The managed
package checks for ABI 10 when loading the plugin.

C ABI 9 introduced `NcHttpCompleteWithStatus`. Pass the transfer flag and HTTP
response code separately. The existing `NcHttpComplete` supplies zero when
a transport has no code. Rebuild the native plugin and managed package together.
See [HTTP status in scripts](../../docs/API.md#http-and-asynchronous-requests).

C ABI 8 introduced `NcRunLimited(instance, timeoutMs, instructionBudget)`.
`NcInstanceCreate` and `NcReset` finish variable initialization without
suspension. To bound top-level code, call `NcRunLimited` once and continue
`NC_SUSPENDED` results with `NcResumeBudget`. The time slice renews on each
resume. Pass the instruction budget each time. `NcCallLimited` limits only
the requested function. See [execution limits](../../docs/Unity.md#limiting-top-level-execution).

## Builds and verification

| Platform | Command | Package output |
| :--- | :--- | :--- |
| Windows x64 | `pwsh Unity/build_windows.ps1` | `Runtime/Plugins/x86_64/NeoCoreUnity.dll` |
| Android | `pwsh Unity/build_android.ps1 -Abi arm64-v8a` | `Runtime/Plugins/Android/arm64-v8a/libNeoCoreUnity.so` |
| iOS device | `bash Unity/build_ios.sh` | `Runtime/Plugins/iOS/libNeoCoreUnity.a` |
| iOS simulator | `bash Unity/build_ios.sh simulator` | Same package path, replacing the device archive |

Android also accepts armeabi-v7a and x86_64, exports only C entry points, and uses
16 KiB alignment. iOS merges the typed bridge/compiler/runtime/backend archives;
managed players use `__Internal`. Build iOS on macOS/Xcode and keep device and
simulator archives separate. Deployment scripts copy licenses and target
`com.neocore.unity`. Close Unity before replacing loaded plugin binaries.

Desktop CMake needs `NEOCORE_BUILD_UNITY_BRIDGE=ON` and
`NEOCORE_BUILD_TESTS=ON`. Build, then run
`ctest --test-dir Build/neocore -C Release --output-on-failure`.
C smoke, boundary, and integration checks cover owned results, signatures,
callbacks, collections, images, modules, and HTTP cancellation.

`pwsh Unity/NeoCore/check_managed.ps1` runs managed P/Invoke tests. Installed
Unity assemblies provide real vector/AOT types. Without an Editor, the standalone
harness uses test-only substitutes and explicitly skips Editor compilation.
`-UnityManaged <Editor/Data/Managed>` chooses an installation. This does not run
Unity PlayMode or an IL2CPP player.

`pwsh Unity/NeoCore/check_unity.ps1 -Unity <Unity.exe>` tests the importer,
Basic sample, PlayMode and domain reload in a temporary Build project. The package
also has Editor and PlayMode test assemblies. Native cross-compilation is distinct
from testing a deployed Android/iOS player.
Add `"testables": ["com.neocore.unity"]` to the host manifest and use Unity Test
Runner's EditMode/PlayMode tabs to run package tests.

## Calling a script from C

Compile this example with [NeoCoreC.h](NeoCoreC.h) and link the matching
NeoCoreUnity library. The script completes synchronously and prints `42`.
Text lengths count UTF-8 bytes, excluding the terminating NUL. A host that
allows suspension must handle `NC_SUSPENDED` and resume the instance.
Do not change or destroy an `NcArguments` list until the call that uses it
returns, including from [host callbacks](../../docs/Embedding.md#keeping-call-inputs-unchanged).

```c
#include "NeoCoreC.h"
#include <inttypes.h>
#include <stdio.h>

static int completed(const NcResult* result)
{
    if (!result) return 0;
    if (NcResultStatus(result) == NC_COMPLETED) return 1;
    uint32_t length = 0;
    const char* text = NcResultError(result, &length);
    fprintf(stderr, "line %d, column %d  ", (int)NcResultLine(result), (int)NcResultColumn(result));
    if (text) fwrite(text, 1, length, stderr);
    fputc('\n', stderr);
    return 0;
}

int main(void)
{
    const char source[] = "export int Next(int n){ return n + 1; }";
    NcResult* result = NULL;
    NcInstance* instance = NULL;
    NcArguments* args = NULL;
    NcProgram* program = NULL;
    int status = 1;
    if (NcGetAbiVersion() != NEOCORE_C_ABI_VERSION) return 1;
    program = NcCompile(source, sizeof(source) - 1, "demo.nc", 7, 1, &result);
    if (!completed(result) || !program) goto cleanup;
    NcResultDestroy(result);
    result = NULL;
    instance = NcInstanceCreate(program, &result);
    if (!completed(result) || !instance) goto cleanup;
    NcResultDestroy(result);
    result = NULL;
    args = NcArgumentsCreate();
    if (!args || !NcArgumentsInt(args, 41)) goto cleanup;
    result = NcCall(instance, "Next", 4, args);
    if (!completed(result) || NcResultKind(result) != NC_INT) goto cleanup;
    printf("%" PRId64 "\n", NcResultInt(result));
    status = 0;
cleanup:
    if (result) NcResultDestroy(result);
    if (args) NcArgumentsDestroy(args);
    if (instance) NcInstanceDestroy(instance);
    if (program) NcProgramDestroy(program);
    return status;
}
```

## Export a host schema

After registering the host on `NcOptions* options`, pass a UTF-8 path and
its byte length, excluding the terminating NUL. Use an existing directory.

```c
const char path[] = "host.json";
if (!NcOptionsExportSchema(options, path, (uint32_t)(sizeof(path) - 1))) {
    uint32_t length = 0;
    const char* message = NcOptionsError(options, &length);
    fprintf(stderr, "%.*s\n", (int)length, message);
}
```

A nonzero return means the file was written. The options remain usable.
Complete each `NcSchemaStruct` declaration with `NcSchemaStructFields`
before export. For a struct with no fields, pass `NULL` and a count of zero.
If a definition is missing, export returns zero before opening the file.
`NcOptionsError` names the struct so you can complete it and retry.

The [schema](../../docs/HeadlessHost.md#export-the-registered-interface)
contains declarations and compile defines. Export does not invoke callbacks
or save object IDs. Set `neoCore.hostSchema` in VS Code to `"host.json"` or
run `neocore --host host.json --check actor.nc`. Repeat the export after
changing registrations and restart the language server.

## Ownership and static contracts

Every successful creation, compile/load, value capture, and result operation
returns an owned handle with a matching destroy function. Destroy accepts null.
A null result indicates allocation failure. UTF-8 result/error/source pointers
remain valid until their result is destroyed; input text is copied. Strings and
map keys preserve embedded NUL bytes.

Instances retain programs. Owned collections retain the runtime and survive
instance reset and public program/instance destruction. Collections preserve
shared identity; structs and vectors copy by value. Hosts declare exact static
signatures before compilation. Boundary argument checks run before script side
effects. Int-to-float widening is allowed; vector dimensions and Vector4 versus
Quaternion must match exactly.

Native objects carry nominal types and 64-bit IDs. A resolver validates each
access; borrowed engine pointers must not survive reentry. Retained named
functions belong to their program. Captured closures belong to their original
instance; reset/destruction invalidates them, including nested closures in
collections. Cross-program value transfer is rejected.

Use all instances/values of one program sequentially on one owning thread.
Dispose managed Program, Instance, CompileOptions and owned Scalar results.
Managed Scalar copies share one handle. Disposing one invalidates the copies.
Since ABI 7, use `Retain()` / `NcValueRetain` for a separate handle to the same
collection. Use `Clone()` / `NcValueClone` for an independent outer collection.
Both operations copy structs by value and share nested collections. Release each
returned native handle with `NcValueDestroy`. Rebuild the plugin and wrapper
together and migrate ABI 6 calls that shared collections to `Retain()`.

Dropped managed values queue native release from their finalizer.
Resources.Drain releases only on the creating thread, automatically before normal
instance/value operations. No VM operation runs on the GC finalizer thread.
Stop script and host work before calling `Resources.DisposeAll()` at teardown.
It processes registered resources once in reverse order, including values from
threads that have exited. Values owned by other live threads stay registered
for retry. Dispose them on their owning threads, including inside thread-pool
tasks before returning. A single error is rethrown after the pass and multiple
failures are reported together in an `AggregateException`. See
[managed cleanup](../../docs/Unity.md#managed-cleanup).

## Migration coverage

| Earlier capability | Typed NeoCore equivalent |
| :--- | :--- |
| Shared programs, independent instance globals | Program.Compile, CreateInstance, Run, Call |
| Methods, properties, per-instance native objects | CompileOptions schema, callbacks/resolver, SetHostObject |
| Instance binding hook and opaque user data | SetHostObject before Run; host state keyed by receiver ID |
| Scalars and vectors | Scalar, int64/binary64, Vector2/3/4, Quaternion |
| Heterogeneous object-shaped maps | Struct/DefineFields and CreateValue(type, fields) |
| Lists/maps/sets/dense and compact arrays | Owned typed values, checked mutations, identity, reserve/resize |
| Raw numeric array views | Bounded CopyTo/CopyFrom with int64/double/int32/float32 storage |
| Script callbacks and reentry | Owned fn values, HostCall.Call, Instance.Call(function) |
| Exported globals | ReadGlobal/WriteGlobal, including exported Vector3 values |
| Imports | Copied .nc sources through SetModuleLoader |
| Compile-time definitions | DefineInt/Float/Bool/String/Null/Identifier, checked token replacements |
| Bytecode images | NcCompileImage from source and NcLoadImage with descriptors and schema validation |
| Sleep, time slicing, timeout | RunLimited, CallLimited, Resume, IsSuspended, Cancel, Reset |
| HTTP/HTTPS | Explicit host transport; HttpClientTransport helper |
| JSON | Declared-type ParseJson and ToJson with named struct fields |
| GC, pools, diagnostics | CollectGarbage, CollectGarbageForFrame, SetDeferredDestruction, HasPendingCollection, pool settings, AllocationStat |
| Logging | Process-wide Diagnostics.SetLogSink/ClearLogSink |
| Importer/AOT/reload | .nc TextAsset importer, link.xml, AOT callbacks, reload/subsystem guards |

Static equivalents replace dynamic compatibility: objects with differently typed
fields use structs; loading source means compiling another checked program or
loading its typed image. Failed calls return Result rather than a dynamic pCall.
Register callbacks before compilation. Image loading requires the matching
schema and fresh bindings; images never store native pointers or live engine IDs.

`NcTypeCollection` accepts `NC_ARRAY` elements of type int, float, bool, enum,
Vector2, Vector3, Vector4 or Quaternion. `NC_ARRAY32` accepts int and float.
Unsupported elements return zero at registration. Read `NcOptionsError` for
the reason. Use `NC_LIST` for strings and other reference types.

List indexed removal is supported. Arrays expose replacement, append, resize,
clear, reserve and bulk copies; they do not provide list removal. Bulk operations
require exact storage width and validate the complete slice before mutation.
No borrowed Span can outlive a resize/reentry. Collection sizes are checked
against representable backend limits; no additional memory cap is imposed.
Bool and vector arrays use checked per-element At/Set; numeric arrays additionally
support bulk copies. Per-instance objects must be bound before the first Run or
Call, because Call initializes the script automatically.

JSON objects require map<string, T> or exact struct fields. Unknown/missing fields
fail. Numeric conversion widens int to float and never truncates float to int.
Vector/compact-float narrowing rejects nonfinite or overflowing results. Vector
JSON is an array; Quaternion order is w,x,y,z. Native objects, functions, cyclic
graphs and nesting beyond 64 levels are rejected.
The inherited JSON codec rejects embedded NUL and invalid UTF-8 in strings and
keys. Compile-time string definitions also reject NUL because source literals
cannot represent it. Length-aware host arguments/results retain NUL unchanged.

Cancel/Reset cannot interrupt an executing callback. Reset discards that instance's
outstanding callback state; HTTP may finish in the background. Runtime destruction
signals transport cancellation and waits for it to return. Custom transports must
observe cancellation. The transport callback runs on a worker and must not
access Unity objects or the VM. The VM cannot forcibly terminate host code.

A script `wait()` can return `NC_SUSPENDED` to the host even for unlimited
execution. Keep the instance and call `NcResume` on subsequent frames until
the result completes or fails. To keep calling other functions during a
transfer, let the script [poll once per frame](../../docs/API.md#processing-responses-each-frame).
Script response callbacks run on the thread driving the instance.

The original NeoScript repository retains its dynamic bridge and Unity package.
This checkout contains the typed NeoCore integration only.

## Program images in ABI 6

Generate an image from source with `NcCompileImage`. Release its `NcBytes`
handle when finished. Keep the bytes for future loads. Program handles
no longer retain or export a serialized image. Managed users can select
`Program.CompileImageToStream` and `Program.LoadImageFromStream` for large
images. See [Unity setup](../../docs/Unity.md).

## Scheduling VM collection with ABI 5

Rebuild the native plugin and managed package together. ABI 5 removes the
fixed work allowance. The VM adjusts to recent demand on every ordinary call.
Keep using `int32_t NcProgramCollectGarbage(NcProgram* program, int32_t force)`.
It returns 1 on success, including an idle call, and 0 for a null program
or a native exception. An interrupted collection can be retried.

If the host tracks remaining frame time, it can instead call
`NcProgramCollectGarbageForFrame(program, availableMicros)`. This uses the
same return convention. Zero requests ordinary adaptive collection. A positive
hint lets the VM do extra releases while time remains.

Optionally call
`NcProgramSetDeferredDestruction(program, 1)` to spread ordinary container
destruction across frames. Call `NcProgramCollectGarbage(program, 0)` once
after all instance updates. Object collection runs before pool page return.
`NcProgramHasPendingCollection` reports object work only. Continue calling the
collector on idle frames for pages whose hold time expires. At a loading
boundary, release host handles and use `NcProgramCollectGarbage(program, 1)`
to drain pending objects and return empty pages without limits.
See [VM collection](../../docs/GarbageCollection.md).
