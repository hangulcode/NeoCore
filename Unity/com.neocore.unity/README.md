# NeoCore for Unity

This package runs statically checked `.nc` through NeoCoreUnity. It preserves
managed script memory, shared programs, independent globals, sleep/time slicing,
and checked native engine IDs.

The packaged Editor configuration supports Windows x64. Player targets are
Windows x64, Android (ARM64, ARMv7 and x86-64) and iOS devices. Native
plugins for macOS and Linux editors and standalone players require a
separate build and importer configuration.

1. Build with `pwsh Unity/build_windows.ps1` from the repository.
2. Add this package.json with **Package Manager > Add package from disk**.
3. Import Basic, attach NeoCoreDemo, and assign demo.nc to Script.

Save `.nc` files as UTF-8 with or without a UTF-8 BOM. The importer creates
a `TextAsset` after checking the file. A malformed UTF-8 sequence or NUL byte
stops import and reports the file, line and byte column. Convert legacy
encodings and UTF-16 to UTF-8 before importing.

When supplying C# strings directly, use well-formed UTF-16. The compiler
reports unpaired surrogates in scripts and loaded modules by file, line
and UTF-8 byte column. Source names, compile-time definitions and method
default expressions report the zero-based UTF-16 index in the input string.
Valid surrogate pairs and literal U+FFFD characters are preserved.

Basic drives a Transform and reboots after domain reload. Build scripts also
package Android plugins and an iOS static archive. Close Unity before
replacing a loaded plugin.

## Host binding example

When you register a type with `options.Object`, supply `options.SetResolver`
before compilation or image loading, even if scripts only pass IDs. The
resolver checks whether the ID is live and matches the requested type.

```csharp
using (var options = new NeoCore.Unity.CompileOptions())
{
    var actor = options.Object("Actor");
    options.SetResolver((type, id) => actors.ContainsKey(id));
    options.Global("GameObject", actor, actorId);
    options.Property(actor, "Position", ScriptTypes.Vector3,
        call => call.Return(Scalar.From(actors[call.ReceiverId].transform.position)),
        call => {
            using (var value = call.Argument(0))
                actors[call.ReceiverId].transform.position = value.AsVector3();
        });
    program = NeoCore.Unity.Program.Compile(script.text, script.name + ".nc", true, options);
}
instance = program.CreateInstance();
instance.Run().RequireCompleted();
```

To use `GameObject.Position` in VS Code, call `options.ExportSchema("host.json")`
after the registrations above, before disposing `options`. Use the project
root as the working directory and set `"neoCore.hostSchema": "host.json"` in
`.vscode/settings.json`. Export once per registration change and restart
the language server. See the [Unity editor menu example](../../docs/Unity.md#export-a-host-schema-for-vs-code)
for an absolute project path, command-line checks and local debugging.

`CreateInstance()` and `Reset()` prepare constants and type defaults.
`ReadGlobal` and `WriteGlobal` never start the script. A list declared as
`export list<int> values=[1,2];` starts as `null`. Call `Run()` or the first
exported function and handle any suspension before reading the populated list.

The host supplies the actor dictionary and ID. Signatures are fixed before
compilation; object liveness remains a runtime resolver check. Per-instance IDs
can be changed with SetHostObject. Callbacks remain rooted after compile options
are disposed until their final native owner is released.

Calls support scalars, vectors, native handles, typed collections, structs, and fn
callbacks. Declare schema structs with Struct/DefineFields; construct values with
program.CreateValue(typeName, fields). The managed package requires native
ABI 10. Rebuild each target plugin with the package. Creation and reset finish global variable initialization in one step.
Use `RunLimited(timeoutMs, instructionBudget)` for top-level code before
`CallLimited`, which limits only the requested function. For a suspended
result call `Resume(0, instructionBudget)` on the next frame. The time
slice renews automatically. Use `Program.CompileImage` to generate checked code from
source and `Program.LoadImage` to load it. The corresponding stream methods
are `CompileImageToStream` and `LoadImageFromStream`. SetModuleLoader supplies .nc
imports. `SetHttpTransport` supplies HTTP/HTTPS. Set `HttpResponse.StatusCode`
through the optional `statusCode` constructor argument to expose the code
through `AsyncRequest.status_code()`. The default is zero when unavailable.
`HttpClientTransport` supplies the code automatically.

If a module loader, HTTP transport or host callback throws, the bridge
reports the exception message or a [fallback message](../../docs/Unity.md#callback-errors)
when the message is null or cannot be read. For example, a failed transfer
calls the script completion function with `false` and the error text.
Keep `CompileOptions` in a `using` block so a failed compile also releases
its callback registrations.

## Values and cleanup

Use using/Dispose for programs, instances, options, and owned collection/struct/fn
Scalar values. Assigning a managed Scalar shares its handle, so dispose it once.
Since ABI 7, use `Retain()` for a separately disposable handle to the same
collection. Update ABI 6 calls that used `Clone()` to share a collection.
`Clone()` now copies the outer collection. Structs copy by value, including
struct elements. Nested collections remain shared.
Collections can outlive the program wrapper; captured closures are invalidated
when their original instance resets or is destroyed.

Dispose owned values on their creating thread, also inside thread-pool tasks.
`Resources.Drain()` releases discarded values on that thread and runs
automatically before normal instance and value operations.

Stop script and host work before calling `Resources.DisposeAll()` at teardown.
It continues past failures and can reclaim values whose owning thread has exited.
Values belonging to another live thread stay registered for retry. Cleanup
rethrows one failure or reports several in an `AggregateException` after the
pass. The editor reload and runtime reset hooks detach the process-wide
log sink even if cleanup fails.

Scalar.CopyTo/CopyFrom transfer bounded numeric array slices with exact storage
width. program.ParseJson(typeName,text)/ToJson(value) use declared field and element
types. Error results carry source coordinates when debug information is enabled.

See Unity/NeoCore/README.md in the repository for the migration matrix, complete
ownership contract, JSON restrictions, platform commands and test instructions.
This package does not compile legacy dynamic .ns sources.
