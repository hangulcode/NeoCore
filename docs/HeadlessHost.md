# Host schemas and headless implementations

The engine exports its registered static interface; the console uses the same
interface to check `.nc` files without loading the engine. Optional script
implementations provide deterministic substitutes for selected host members.
Neither workflow changes the engine's real bindings, object lifetime checks or
per-instance execution model.

## Export the registered interface

All three host APIs write the same JSON format. Export once the host
registrations and compile defines are complete.

- In [Unity or C#](Unity.md#export-a-host-schema-for-vs-code), call `options.ExportSchema("host.json")`.
- In [C](../Unity/NeoCore/README.md#export-a-host-schema), call `NcOptionsExportSchema(options, "host.json", 9)`.
- In C++, include `NeoCoreHostSchemaIO.h` in the embedding host and use the following code.

```cpp
NeoCore::HostSchemaDocument document;
document.schema = registeredSchema;
document.defines = compileOptions.defines;
std::string error;
if (!document.SaveFile("host.json", error)) {
    ReportError(error);
}
```

`HostSchemaDocument::ToJson` and `FromJson` operate on strings. `SaveFile` and
`LoadFile` use UTF-8 paths. If memory runs out while building or encoding
the schema, `ToJson` and `SaveFile` return `false`. The previous JSON string
or file stays intact because the writer opens the file only after encoding
the complete schema. Failed reads leave the output document unchanged.

For native inheritance, `Validate`, `Prepare`, `ToJson` and `SaveFile` report
the same member conflicts even when the child member was registered first.
For example, if `Mover` registers events through `On`, a property named `On`
on its parent makes export fail. The previous JSON string and file stay
intact. Rename the property or change the event registration method, then
export again. See [native inheritance](HostBindings.md#native-inheritance-and-casts).

Finish every struct declaration before exporting, even if no member uses
the type. `HostSchema::Validate` permits forward declarations during
registration. `Prepare`, `ToJson` and `SaveFile` require a field definition
and name the unfinished struct on failure. Use `schema.DefineStruct(id, {})`
for an empty struct. An unfinished declaration leaves the previous JSON
string or file intact. Complete the definition and retry the export.

The versioned JSON includes native types, structs and field defaults, nested
collection/function/coroutine types, methods, readable/writable properties,
event signatures, globals and typed compile defines. Integer defaults retain
all 64 bits. A floating-point field default is stored as 16 lowercase hexadecimal
digits with no separators, preserving its bits (including signed zero) across
exporters and readers with different host locales.
Registration order and schema-local IDs are preserved. Resolver callbacks,
implementations, live objects, object IDs and file paths are not serialized.

The reader accepts versions 1 through 5. Version 1 has ordinary methods. Version 2
adds `parameterDefaults` for trailing inputs. Loading validates each default.
The compiler fills omissions and mock implementations receive the full signature.
See [default registration](HostBindings.md#default-arguments).

Version 3 adds `enums` with a name and a list of `members` containing a name and
signed 64-bit value. On a method, the optional `parameterEnums` list aligns with
`parameters`. Each nonempty name requires a matching predefined enum. The
underlying slot remains an integer in the host callback and mock implementation.
Use the optional final output argument to `HostSchemaDocument::LoadFile` or
`FromJson` to obtain the prepared table for `CompileOptions::symbols`. Documents
without enums or inheritance use version 1 or 2. See
[predefined enum inputs](HostBindings.md#predefined-enum-inputs).

Schema import reads arrays of declarations in order. This preserves type
and binding IDs and avoids rescanning earlier members in large schemas.

Version 4 adds `Enum` entries in `types` for enums used in host signatures.
Each entry names a definition in `enums`. Method parameters and results,
properties, struct fields and callback signatures use the corresponding type
ID. An enum default uses a typed expression such as `Mode.Off`. Headless
implementations must use the declared enum type for these slots. A bare
integer is rejected. A name listed as an enum in `types` cannot also appear
in `parameterEnums`. Version 5 adds native inheritance. A native type's
`element` field contains its parent type ID or zero for a root. Register
parents first. The writer selects version 5 whenever a native type has a
parent, even in a schema without enums. Otherwise it selects 4 for enum type
entries, 3 for predefined enums, 2 for method defaults or 1 for the base
format. These are schema versions, independent of the saved program and VM
bytecode versions. See [native inheritance](HostBindings.md#native-inheritance-and-casts).

Export again whenever the registered interface or compile defines change.

## Check files or use language diagnostics

```sh
neocore --host host.json --check scripts/main.nc
neocore --host host.json --max-errors 100 --lsp
```

Both modes use the typed compiler and imported modules. `--check` also compiles
the backend but does not run file initialization. Schema-only `--file` runs
ordinary script code; the first accessed host member without an implementation
fails with its name, for example `no host implementation: Services.Log`.
Host globals are symbolic objects in this mode, not a simulation of the engine.
The normal embedding API still requires complete `HostBindings`.

For VS Code, set `neoCore.hostSchema`, optionally `neoCore.hostImplementation`
and `neoCore.resourceRoot`, and the editor diagnostic limit
`neoCore.maxDiagnostics` (default 100). Relative paths start at the workspace
folder. Changing these settings restarts the language server. After replacing
a schema at the same path, run **NeoCore: Restart Language Server** in the
Command Palette. After a startup failure, **Retry** in the
[error notification](../Tools/vscode-neocore/README.md#language-server-startup-and-recovery)
also reloads the file.

## Debug a script host

F5 and Ctrl+F5 use the same schema, implementation and resource directory
as the editor. For another DAP client, start the adapter with the same options
as the console and pass the application path as `program` in the launch request.

```sh
neocore --dap --host host.json --host-impl tools/fake_host.nc --resource-root data
```

Each launch loads the saved files and creates a fresh host. The implementation
initializes before the application. Set breakpoints in either file or in
their imports. A schema alone supplies types and symbolic objects. Calling a
missing implementation raises a runtime error naming the member. The adapter
runs the script in the console process. It cannot attach to a game engine.
File output through `--output-root` remains available only for CLI execution.

When `Change` assigns `this.Name = "changed"` and the host binds the setter
to `SetName`, stepping into the assignment or breaking in the setter shows
`SetName` directly above `Change` in the call stack. Select `Change` to
inspect the caller's locals at the assignment. The debugger skips the
generated property write and binding helpers.

Set `neoCore.libPath` to share one module directory between the editor and
debugger. DAP clients select it with `libPath` on launch. This does not
relocate the application, schema, implementation or resource root.

## Entry-only private access for tests

The console can let one test entry file access private declarations in its
directly imported modules without changing their `public` modifiers:

```sh
neocore --entry-private-access --host host.json --host-impl tools/fake_host.nc \
  --file tests/state_test.nc
neocore --entry-private-access --host host.json --check tests/state_test.nc
```

Only the actual source file named by `--file` or `--check` receives this permission,
including its function bodies. It may use `alias.name` for an imported module's
private function, global variable, constant or struct. Constants remain read-only,
and type, declaration-order and host-lifetime checks still apply. The flag is not
accepted by the menu, named samples, `--emit-backend`, LSP or DAP.

Imported modules and the `--host-impl` file retain ordinary visibility. Import
aliases share one module initialization and one set of globals. The permission
is local to this compilation and adds no VM access check.

Keep application entry-point checks separate and run them without the flag. Use
this exception only for tests that intentionally depend on module internals.
Public `Program::Compile` and `Runtime::Compile` have no option for enabling it;
the console uses a separate internal compilation entry point. Omit the flag for
the existing private-access diagnostics.

## Optional unused-declaration warnings

```sh
neocore --check app.nc --warn-unused
neocore --host host.json --host-impl tools/fake_host.nc \
  --entry-private-access --check tests/state_test.nc --warn-unused
```

`--warn-unused` is accepted only with `--check`. After successful type checking it
examines file-scope constants, global variables and named functions throughout the
entry file's import bundle. Each warning includes the original file, line, column
and declaration name. Warnings go to stderr; compilation still succeeds with exit
code 0. Compilation errors retain their ordinary diagnostics and nonzero exit code,
and do not produce unused warnings. Checking never executes initializers.

A constant reference in another constant, a `case` label or a struct field default
counts as a use. Globals assigned but never read receive a distinct warning. Local
variables, parameters, struct fields, host-schema declarations and compiler-generated
helpers are excluded. Function calls and function values passed to callbacks or
host implementations count as uses. Self-recursion alone does not count.
Host-callable exported functions and globals are exempt; `public` alone does not
mark a declaration used.

This is reference analysis, not complete execution reachability. References inside
uncalled functions and branches still count, and mutually referencing unused
functions may remain unreported. Compound updates and reads of aggregate owners
also count as reads. A warning is a cleanup hint, not proof that deleting the
initializer or declaration preserves side effects. No code is removed or rewritten.

Results describe this entry file's bundle, not every possible application or test
entry. Check a test entry to include its references; `--entry-private-access` grants
access without itself marking declarations used. With the warning option omitted,
compilation performs no additional usage recording or analysis traversal. The
warning pass does not change generated bytecode or add VM checks.

## Implement selected members in .nc

```sh
neocore --host host.json --host-impl tools/fake_host.nc \
  --resource-root data --debug --file scripts/main.nc
```

The application stays the entry file with or without `--host-impl`. Use the
same application source in the engine, console and debugger. The application
keeps its host exports, type names and source locations.

The implementation initializes once before the application in the
**same program and instance**. It has its own globals and imports and can use
normal typed collections, closures, `print` and typed JSON APIs. The application
needs no import for this initialization. An explicit import of the same file
can access its public helpers and shares the initialized module. Importing
the application from the implementation would create a cycle.

With `--host-impl`, `--check` and the language server also support checking
an individual dependency. If the implementation imports the checked file
directly or transitively, the checker treats that file as an imported module.
It follows the module's own imports and reports errors at their original
locations. The language server uses open buffers, including unsaved edits.
An actual import cycle such as `impl.nc` → `shared.nc` → `impl.nc` is still
an error.

For example, when both `app.nc` and `impl.nc` import `shared.nc`, use
`neocore --host host.json --host-impl impl.nc --check shared.nc` to check
the shared module. Passing this check does not make the module a valid
application entry. Running, debugging or emitting backend code with
`shared.nc` as the entry still rejects the implementation's import of it.

The compiler links registered functions directly to typed host calls.
`--emit-backend` uses the same schema and implementation options. Neither
`--check` nor `--emit-backend` runs the initializers.

Assume the schema declares `Services.UserData`, type `UserDataService`, and
`SetInt(string, int)` / `GetInt(string, int) -> int`:

```nc
map<int,map<string,int>> stores = {};
UserDataService userData = Headless.New_UserDataService();

UserDataService GetUserData(ServiceRoot self) { return userData; }
void SetInt(UserDataService self, string key, int value) {
    int id = Headless.Id_UserDataService(self);
    if (!stores.contains(id)) stores[id] = {};
    stores[id][key] = value;
}
int GetInt(UserDataService self, string key, int fallback) {
    int id = Headless.Id_UserDataService(self);
    if (!stores.contains(id)) return fallback;
    if (!stores[id].contains(key)) return fallback;
    return stores[id][key];
}

Headless.Bind("Services.UserData", GetUserData);
Headless.Bind("Services.UserData.SetInt", SetInt);
Headless.Bind("Services.UserData.GetInt", GetInt);
```

Every implementation receives its owning native type as the first argument,
followed by the declared parameters. Return and argument types must exactly match
the schema. `Headless.Bind` is a file-scope declaration with a literal member path
and a named function. Duplicate registrations, including aliases for the same
member, are errors. Unregistered members retain the explicit missing-member error.

An implementation can use `Headless` solely for `Bind`. For example, given
a global `root` of type `Node` with `Get(int) -> int`, this complete implementation
makes `print(root.Get(2));` print `3`.

```nc
int Get(Node self, int value) { return value + 1; }
Headless.Bind("Node.Get", Get);
```

The console supplies the initial `root`. Mapped methods and property accessors
still validate the receiver before entering the implementation.

Canonical paths are `OwnerType.Method`, `OwnerType.Property.get` /
`.set`, and `OwnerType.AddEvent.EventName` (using the actual event method name).
Paths through declared global objects and native-valued getters are also accepted,
such as `Services.UserData.SetInt`. A readonly property's path without `.get` is
an alias for its getter. All objects of an owner type share the implementation;
the `self` ID distinguishes their individual state.

The console prepares one callback signature per implementable member. It
indexes each type's properties and methods once, even when several properties
lead to the same type. The compiler and language server follow only the
segments in a `Headless.Bind` string literal. For example, if `root.Next.Other`
and `root.Other.Next` have the same type, both paths to its `Get` method
select the same binding ID. Registering both is a duplicate. A path cannot
visit the same type twice. The console never enumerates all possible paths
or creates runtime events for these declarations. Members with `out`
parameters still require a native implementation.

For each native type `Node`, the console supplies:

- `Headless.New_Node()` creates a fake object with a fresh ID.
- `Headless.Id_Node(value)` returns its ID, or zero for null.
- `Headless.Destroy_Node(value)` invalidates its ID.
- `Headless.SetGlobal_this(value)` replaces a declared global named `this`.
  The same `SetGlobal_NAME` form is generated for other declared globals.

Use the declaring class in the canonical path for an inherited member.
For example, bind `Entity.Id.get` once when `Mover` inherits `Id` from
`Entity`. The first parameter of that getter has type `Entity`. The console
resolver accepts a live `Mover` ID for an `Entity` request.

Mock globals start with objects of their declared types. If the schema
declares `this` as `GameObject` and a test needs a derived `Mover`, put the
following line in the implementation file, alongside the member bindings.

```nc
Headless.SetGlobal_this(Headless.New_Mover());
```

The application can now use `Mover mover = this as Mover;` during
initialization. Check `mover != null` before calling `mover.MoveX(distance)`.
Without the implementation, the default `GameObject` fails that cast. In
both modes, `this.MoveX(distance)` is a compile error when only `Mover`
declares `MoveX`. The debugger follows the same rules.

Native receiver IDs are validated on every mapped call. Destroyed objects cannot
be used as live receivers and IDs are not reused. Store per-object properties and
event callbacks in maps keyed by ID; storing a callback retains its closure.
The implementation can expose explicit public helpers to deliver fake events.

### Synchronous implementations

A member registered with `Headless.Bind` must also work inside a synchronous
callback, such as a sort comparator. The compiler checks each bound function,
the named helpers it calls and any mapped members it reaches. The CLI and
language server report the offending call in the source that contains it.

The following operations are forbidden on these paths even if the application
only calls the member directly.

- `sleep`, `yield` and indirect calls through function values, even when the
  function would return immediately.
- `AsyncRequest.get`, `AsyncRequest.post`, `AsyncRequest.wait` and `system.async_poll`.
- `coroutine.resume` and `coroutine.close`.

A mapped function can still create a request, add headers, read `status_code()`
or call `AsyncRequest.close()`. It can create a coroutine and read its status.
To defer work, store a callback in the mapped function and invoke it later from
an ordinary event-delivery helper outside the synchronous call. Application code
can still submit requests, process responses and run coroutines there.

## Read resource text

Only the implementation module can access the `Headless` API, including through
an aliased API object. Ordinary application modules cannot call its methods.

`Headless.ReadText(relativePath)` reads UTF-8 text relative to `--resource-root`;
the default root is the application file's directory. A leading UTF-8 BOM is
removed, while newlines are preserved. An empty file returns an empty string;
an unreadable file or an absolute path returns null.
Resource-root resolution is not a filesystem sandbox.
Implement a schema's `Resource.LoadText` by returning `Headless.ReadText(path)`;
large JSON data files need not become source-code literals.

### Windows device names

On Windows, both `Headless.ReadText` and `Headless.WriteText` check each directory
and file name in the relative path before opening it. Both slash styles separate
components. A reserved name makes a read return `null` and a write return `false`.
`Headless.LastError()` identifies the rejected component. No file is created or
replaced. Paths containing a NUL byte also fail.

The check ignores ASCII case, everything from the first dot and spaces at the
end of the remaining name. It covers [Windows device names](https://learn.microsoft.com/en-us/windows/win32/fileio/naming-a-file#naming-conventions)
(`CON`, `PRN`, `AUX`, `NUL`, `COM1` through `COM9`, `LPT1` through `LPT9`,
including the superscript digits `¹`, `²` and `³`). The host also reserves
`COM0`, `LPT0` and the [console names](https://learn.microsoft.com/en-us/windows/console/console-handles)
`CONIN$` and `CONOUT$`.

For example, `save/NuL.tar.gz`, `NUL .txt` and `COM¹/state.json` fail.
`null.txt`, `COM10` and `save.NUL` are ordinary names. Other platforms do
not apply the Windows device-name rule.

## Write checkpoint text

`bool Headless.WriteText(string relativePath, string text)` writes UTF-8 bytes,
preserving newlines. It is available inside the host implementation module.
An empty string creates an empty file. To enable writes,
pass an existing directory explicitly. For example, with `out` already created:

```sh
neocore --host host.json --host-impl fake_host.nc --output-root out --file simulate.nc
```

Inside the host implementation:

```nc
if (!Headless.WriteText("checkpoint.json", json)) print(Headless.LastError());
```

- The output root is independent of `--resource-root`. Omitting `--output-root`
  disables writes. Compile checks and LSP diagnostics can type-check the call
  without enabling file access.
- Use a relative filename or a path through existing subdirectories. Both slash
  styles separate components. Empty components, `.` and `..` are rejected before
  normalization, including `./abc/file` and `a/../b`. Absolute, drive-qualified
  and UNC paths are rejected. Names ending in a dot or space, names beginning
  with `.neocore-tmp-`, control characters and `:<>"|?*` are also rejected.
  The [Windows device name rules](#windows-device-names) apply to directories and filenames.
  The writer does not follow symbolic links or
  Windows junctions below the root. The destination must be a regular file or
  a new filename.
- Each save writes and flushes a separate temporary file in the destination
  directory, then atomically renames it over the destination. A failed save
  returns `false` and preserves the previous file. After a save returns
  `true`, readers can use the same directory as their `--resource-root`.
- `Headless.LastError()` reports the latest file-operation error and is empty
  after a successful read or write. A null write path or text returns `false`.

## Multiple compile diagnostics

`CompileOptions::diagnosticLimit` bounds independent diagnostics across the import
bundle (default 100; console `--max-errors N`, range 1..10000). The C++
`Error::diagnostics` list contains message, original filename, line and column.
Legacy `Error.message/sourceName/line/column` still report the first diagnostic.
The CLI prints the list and exits with failure; LSP publishes it per source file,
including unsaved open-module overlays.

When several files import the same malformed module, its diagnostic occupies one
slot. The bundler reports each distinct combination of source name, line, column
and message in the order it first encounters it. For example, with `--max-errors 2`,
a syntax error in a shared module leaves one slot for a later missing import.

The parser recovers at statement/block boundaries and the checker continues with
other statements and functions. Invalid declarations suppress dependent follow-up
errors. Independent missing imports are collected. Unrecoverable lexical/module
structure errors can stop the affected compilation phase; the compiler does not
invent executable code for an invalid bundle.

The console regression `neocore_headless_cli_regression` covers schema-only
checking, script implementations, file-backed JSON, closure events, ID deletion,
missing members, private helpers, wrong signatures, CLI and LSP diagnostics.
