# NeoCore for Visual Studio Code

This extension supports the statically typed `.nc` language. It uses the NeoCore
console's `--lsp` and `--dap` modes; source is checked by the typed frontend before
the shared VM backend receives its internal representation.

## Setup

Build the NeoCore console with the root `NeoCore.sln` or with CMake. From the
repository root, run `npm ci --ignore-scripts --prefix Tools/vscode-neocore`
to install the extension dependencies, including `jsonc-parser`. Open this
extension directory in VS Code and press F5 to start an Extension Development
Host, or package it with the VS Code extension packaging tool.

Open the NeoCore repository in the development host. Native Windows builds under
`Build/Windows/bin/x64/{Release,Debug}` and CMake builds under
`Build/neocore/bin/{Release,Debug}` or `Build/neocore/bin` are discovered
automatically. For another installation, set `neoCore.debugAdapterPath` to the
typed `neocore` executable. `neoCore.languageServerPath` can select a separate
typed executable; otherwise it uses the debugger executable.

The extension starts local compiler processes only in trusted workspaces.

Windows source paths default to lowercase. In a case-sensitive folder set
`"neoCore.lowercasePaths": false` in workspace settings. The extension passes
`--preserve-path-case` to the language server and debugger so that `Wallet.nc`
and `wallet.nc` can refer to distinct modules. The language server restarts
when you change the setting. Start a new debug session to use the new value.

The language server, F5 and Ctrl+F5 share the following optional workspace
settings. In `.vscode/settings.json` you can use relative paths or
`${workspaceFolder}`. Relative settings start at the workspace folder even
when a launch configuration changes `cwd`.

```json
{
  "neoCore.libPath": "shared",
  "neoCore.hostSchema": "tools/host.json",
  "neoCore.hostImplementation": "tools/mock.nc",
  "neoCore.resourceRoot": "data"
}
```

The [console host](../../docs/HeadlessHost.md) reads an exported schema.
[Unity and C#](../../docs/Unity.md#export-a-host-schema-for-vs-code) can
generate it with `CompileOptions.ExportSchema(path)`. C hosts use
`NcOptionsExportSchema`. After replacing a schema at the same path, run
**NeoCore: Restart Language Server** and start a new debug session.
A script implementation can supply behavior for host members. With only
a schema, the debugger can stop in the script and reports the name of
any unimplemented member when it is called. The adapter runs a local
script host and cannot attach to a running game. Save changes to scripts
before launching. The language server also sees unsaved edits.
`neoCore.maxDiagnostics` limits editor errors (default 100).

### Language server startup and recovery

If the executable is missing, initialization fails or the server stops
unexpectedly, the extension shows one alert for that attempt. It includes
the end of the server's error output when available. For example, an incorrect
`neoCore.hostSchema` path produces a file error naming the missing schema.

- Choose **Open Settings** to check the NeoCore paths. Changing a NeoCore
  setting or the workspace folders restarts the server automatically.
- Choose **Retry** after fixing a file at the same path. To retry after
  dismissing the alert or to load a newly exported schema, run
  **NeoCore: Restart Language Server** from the Command Palette.

While the server is down, hover, completion and other editor requests do
not start more processes. The extension clears stale language diagnostics
and sends the current text of all open `.nc` documents on restart, including
unsaved edits. The Outline view refreshes without another edit.

## Language support

- `.nc` syntax highlighting and snippets use explicit types, typed collections,
  structs, and `fn(...) -> T` function values. Removed `var`, `fun`, and public
  `int32`/`float32` scalar declarations are highlighted as invalid.
  Completion and syntax highlighting recognize the reserved words `is`,
  `as` and `out`. Use `out value` for an output argument.
  The grammar treats `set` and `fn` as identifiers in `Kind.set` and `s.fn`
  and as types in `set<int>` and `fn(int)->void`. An unfinished import leaves
  the next statement highlighted. The module name can start on the line
  after `import`, and `as` can follow blank lines or comments. A constructor
  keeps its type highlight when `(` starts the next line, including after
  an assignment, `return`, `..` or a conditional operator.
  Splitting `list` from `<Vector3>` or `fn` from `(Vector3, Quaternion)->int`
  across lines or a block comment preserves the argument type highlights.
- Compiler diagnostics update for open and changed documents, including unsaved
  text. Imported open documents overlay their saved files. Diagnostic locations
  are translated to original module paths and UTF-16 editor columns.
- Completion, hover, and signature help resolve variables in the scope at the
  cursor. For example, if two functions each declare `v`, typing `v.` shows
  methods for the type declared in the current function. Function signatures
  include parameter and return types, including enums from the host schema.
  Lambda parameters remain visible while entering an assignment, a return
  value or a callback argument. Method lookup uses the same tokens for all
  three features, including `"x"..v.len()` and `v. /* note */ len()`.
  Coroutine operations appear on the `coroutine` module. Lists of collections
  omit `find` and `contains`. Lists of structs also omit `sort`, as do maps
  with struct values. Completion, hover and signature help follow methods,
  function results, fields and indexing in expressions such as
  `a.concat(b).len()` and `rows[0].contains(1)`. This includes results of
  imported functions such as `math.fixed(2.0, 2).find("1")`,
  `system.utc_parts(0).len()` and `system.set(xs).contains(1)`.
  Collection methods use concrete argument and return types. For example,
  `m.keys().append(` takes a string when `m` is a `map<string, int>`.
  Conditional expressions keep member help when one branch is `null` and
  the other has a type that allows it. For example, `(ready ? names : null).`
  offers list methods when `names` is a `list<string>`.
  Host chains follow schema properties and method results without execution.
  With a host schema, type `button.AddEvent("` to see the available event
  names and callback types. Select a name to replace the text between the
  quotes. The list includes inherited events for that registration method.
  Completion and hover mark setter-only properties with `(write-only)`.
  Direct imports offer public symbols after the alias, including structure
  fields on typed values and parameter defaults on functions. If `hero.Get()`
  returns a public `stats.Stats`, typing `hero.Get().` offers its fields even
  with only `import hero;`. Completion, hover and signature help use the
  originating module name or your direct alias when available. To write
  `stats.Stats` yourself or call a function in `stats`, import it directly.
  Signature help uses the declared parameter types of a function variable.
  When you pass a lambda directly, the comma in a return type such as
  `map<int,int>` stays inside the type. In `Apply(fn()->map<int,int>{return {0:7};}, `
  the editor highlights the second parameter of `Apply`.
  Completion, hover and signature help follow the result of an immediately
  invoked lambda or a call such as `(ready ? First : Second)().trim()`
  when both functions have the same signature and return a string.
  If the inner call is unknown, the outer call's signature stays hidden.
  Completion, hover and signature help use the destination type of an
  assignment. For example, `(s = "abc").sub(1, 1)` offers the same help
  as `s.sub(1, 1)` for a `string s`.
  For a `set<string> tags`, `tags[0].` has no suggestions because sets
  do not support indexing. Type `tags.values()[0].` to see string methods
  on an element of the returned list.
  In `rows[0].tag.`, suggestions depend on the row's `tag` field. If it
  has no such field, a local `string tag` cannot supply string methods.
  Completion works while typing `a.concat(b).le` or `words[0].` before
  a closing brace, the next statement or the end of the file. A following
  `if`, `return` or `print` statement preserves both the method list at
  `words[0].` and signature help at `words[0].sub(1, `. A valid method name
  or argument can continue on the next line. An unfinished call such as
  `print(words[0].le;` also retains completion.
  Completion and signature help also work in unfinished `if`, `else if`,
  `while`, `for`, `foreach` and `switch` headers. For example, type
  `if (words[0].` to see string methods before closing the condition.
  Local scopes include switch cases and
  single-statement `foreach` loops. Enum constants appear
  on the type (`Kind.A`). A variable of type `Kind` does not expose them.
- The [shared analyzer](../../docs/EditorAnalysis.md) reuses syntax trees and
  filters existing member candidates during prefix edits. The client sends
  UTF-16 changes to compatible servers and ignores stale responses. Edits
  take effect immediately. The server schedules one compiler check per
  affected document 120 ms after the last change. Completion, hover and
  signature help can use updated declarations before diagnostics arrive.
- The extension watches `**/*.nc` in workspace folders. Creating, changing
  or deleting a module on disk refreshes the documents that import it,
  including indirect imports and previously missing modules. Open buffers
  take precedence until you close them. Files outside the workspace are
  outside the watch scope.
- While a delimiter is open or an import is unresolved, the editor still offers
  local enum members and public enums from other resolved direct imports.
  When a string is missing its closing quote, editor queries resume on the
  next line. Unknown characters and malformed numbers also allow later
  queries. Comments suppress suggestions through the closing delimiter or
  the end of the file. Signature help stays available inside string arguments.
- An error inside an imported function body can leave its public signature
  and other declarations available. The server reads the current text,
  including unsaved renames. Compiler diagnostics remain visible.
- Use **Go to Definition** (F12) on a script name to open its declaration.
  In `player.stats.health`, selecting `health` opens the field of the resolved
  struct. Imported declarations open in their original files. Selecting an
  import alias opens the module. Built-in and host APIs have no script location.
- Use **Go to Symbol in Editor** (Ctrl+Shift+O on Windows and Linux,
  Cmd+Shift+O on macOS) or the **Outline** view to browse functions, globals,
  constants, structs and enums in the current document. Expand a struct or
  enum to see its fields or members.
- Completion uses declarations and known return types. The compiler determines
  whether a call is valid. Find References and Rename remain unsupported.
  See [editor analysis](../../docs/EditorAnalysis.md#go-to-definition-and-document-symbols).

## Debugging

Run **NeoCore: Create Launch Config**, open a `.nc` file, then press F5. Ctrl+F5
uses the same typed compilation path without stopping at breakpoints.
On Windows the launch provider also accepts `.NC`, `.Nc` and `.nC`. Other
platforms require `.nc`.

The command creates `.vscode/launch.json` in the first workspace folder if
the file is missing. In an existing UTF-8 file it adds **Debug NeoCore** to
the `configurations` array, creating that property if needed. It preserves
comments, trailing commas, indentation, line endings and an optional UTF-8
BOM. If the name already exists, the command opens the file without writing
it, so custom options remain intact.

Save pending edits before running the command. A syntax error, a duplicate
`configurations` property or a value other than an array of objects stops the
update and leaves the file unchanged.

A relative `program` starts at `cwd`. For example, `"cwd": "src"` and
`"program": "main.nc"` launch `src/main.nc` in the workspace. An omitted or
relative `cwd` uses the workspace folder as its base. Without a workspace,
use an absolute `cwd` or an absolute `program` (including `${file}`). In the
latter case the program directory is the base for `cwd`. Paths inserted
by `${file}`, `${fileBasename}`, `${fileDirname}`, `${relativeFile}` and
`${workspaceFolder}` preserve literal `$&`, `$$` and variable names. For example, launching `${file}` with `cost${workspaceFolderBasename}.nc`
open runs that exact file even if `costDemo.nc` exists in a workspace
named `Demo`.

Starting a NeoCore session clears previous **NeoCore Debug** compile errors
and preserves language server diagnostics in the Problems panel. Editing or
closing a file clears its debug errors.

```json
{
  "version": "0.2.0",
  "configurations": [
    {
      "type": "neocore",
      "request": "launch",
      "name": "Debug NeoCore",
      "program": "${file}",
      "cwd": "${workspaceFolder}"
    }
  ]
}
```

On Windows, VS Code can open a project on a `subst` drive. If `W:` maps
to `D:\Project` and `W:/main.nc` imports `util`, open `W:/util.nc` to
set breakpoints in that module. You can also keep `program` on another drive
and set `"libPath": "W:/"` for the debugger. Use one path per file across
the workspace, launch configuration and breakpoints. Mixing `W:/util.nc`
and `D:/Project/util.nc` can open a second tab or miss a breakpoint.
Projects opened through junctions or symbolic links remain
[outside the supported scope](../../docs/StaticTyping.md#script-modules).

By default, F5, Ctrl+F5, the console and the language server resolve
`import tasks;` only to `tasks.nc` beside the importing file. The single-path rule is fixed.
If that file is missing or unreadable, loading fails. No automatic search of
`Lib` or parent directories is allowed.

Set `neoCore.libPath` to select one directory for the editor and for
launches that omit `libPath`. This includes nested imports and job workers.
The console equivalent is `neocore --file main.nc --lib-path shared`.

An explicit `libPath` in `launch.json` overrides the setting for that launch
alone. Relative launch overrides start at `cwd`. For example, use
`"libPath": "${workspaceFolder}/test-modules"` to run with another set of
modules, or `"libPath": ""` to load beside each importer. The editor keeps
using its configured directory. Remove the launch override to use the
same files for both. The console does not read VS Code configuration files.

The adapter supports unconditional line breakpoints, continue, pause, step into,
step over, step out, call stacks, locals and globals, collection expansion,
variable-name evaluation, and runtime exception details. Imported `.nc` files
keep their original file/line locations. Set a breakpoint on the `switch`
keyword to stop before evaluating the selector, including in multiline
headers. If the first selector instruction is on a separate line, you can
also break there. Selector errors point to the failing expression. Stepping
skips automatic case exits and the implicit end of global code.

You can add or remove line breakpoints while the script runs. The adapter
applies each change between VM slices, including while the script is waiting
in `sleep`. A new breakpoint stops the next time execution reaches the line
after the change takes effect. You do not need to pause or restart the script.

The Debug Console continues to show `print` output from background jobs
while the main script is paused. Each call keeps its default newline or
explicit suffix. The adapter splits long output at UTF-8 character boundaries
and sends all parts of one call together, even when several jobs print at once.

A breakpoint on a one-line lambda can stop at its declaration and again
when the lambda runs. **Step Into** skips the generated function that
creates the closure. To stop only when the lambda runs, put the body on
a separate line and set the breakpoint there.

On a line such as `k = outer(inner(1));`, **Step Into** enters `inner`.
**Step Out** returns to the same line before the call to `outer`. Use
**Step Into** again to enter `outer`, or **Step Over** to finish the line.
When no work remains on the calling line, **Step Out** advances to the next
executable line.

At the end of a coroutine, **Step Over** stops in the code that last
resumed it. At `yield`, **Step Over** waits for that coroutine to run again.
In a coroutine entry function, **Step Out** follows control back to the
code that resumes after a `yield` or return. If the coroutine closes its
waiting parent, the debugger stops in the next surviving caller. Inside a
nested function, **Step Out** waits for that function to return, even if it
yields first.

If you use **Step Over** or **Step Out** on `coroutine.resume(child)` and
the child closes the waiting parent, execution stops back in the code that
resumed the parent. If several callers close, the debugger follows the step
to the nearest surviving caller. Breakpoints in the child still work.

If the suspended coroutine is discarded, its pending **Step Over** or
**Step Out** cannot stop a new coroutine. Breakpoints in the new coroutine
still work.

**Locals** lists local variables, arguments and captures. To see a global,
add its name to **Watch** or hover over it while paused. The debugger checks
local declarations first and then looks in the selected frame's module.
Watch and hover reuse the result for that frame until execution resumes.
A saved exception snapshot contains only local values. Globals display
`not available` after a fault.

Locals reserves room for names and scalar values before expanding children.
Children share the remaining space in the frame's 1,024 value nodes and
64 KiB of string text. With more than 1,024 local declarations, Locals shows
1,023 and a final `...` row with the number left out. You can still inspect an
omitted local by name while paused. Each global has a separate display budget.

In Locals and Watch, struct fields appear in declaration order. Within
the space assigned to the struct, the debugger reserves room for up to
64 fields and reads scalar values first. If a large list precedes a
score and a name, expand the list to see its `...` row. The score and
name remain visible alongside the list. Expanding a large collection
uses spare space without cutting a smaller list or shortening map keys
that already fit inside another struct.

In Locals and Watch, expand a `Quaternion` to see `w`, `x`, `y`, `z` in that order.
For example, `Quaternion()` shows `w = 1` and three zeros. A `Vector4` uses
`x`, `y`, `z`, `w`.

Expand a function in Locals to see its captured variables with their source
names and declared types. Sets show up to 64
elements in iteration order, subject to the snapshot limits. Their displayed
indices describe that snapshot only. A value hidden by the depth limit can
still be expanded through a shallower reference. Array summaries preserve enum types and
string map keys use script escapes.

For DAP clients, `setBreakpoints` accepts both `breakpoints` and the legacy
`lines` array. If both are present, `breakpoints` takes precedence. An empty
`breakpoints` array clears only the specified source's breakpoints.
`stackTrace` accepts a zero-based `startFrame` and a page size in `levels`.
Omitting `levels` or passing zero returns the rest of the snapshot.
Frame IDs stay stable across pages and `totalFrames` counts the full snapshot.

While stopped, the debugger waits for the next request or end of input.
During execution it checks for `setBreakpoints`, pause, disconnect and input
EOF between bounded VM slices. An incomplete request stays buffered while
execution continues. The language server can [answer requests while diagnostics
are pending](../../docs/EditorAnalysis.md#diagnostic-scheduling-and-file-changes).
Native callbacks must return before the VM can process another request. Runtime
faults retain a bounded, read-only snapshot. A fault cannot be resumed.

Conditional breakpoints, hit conditions, and logpoints are reported as unverified.
Expression evaluation does not execute arbitrary code. A snapshot retains at most
64 frames and applies the shared debugger's value/text budgets. The framing limit
is 8 MiB per request. The console checks standalone programs against its available
host schema; engine-specific bindings require that engine's typed host integration.

## Regression checks

```sh
npm ci --ignore-scripts --prefix Tools/vscode-neocore
npm run test:grammar --prefix Tools/vscode-neocore
node --check Tools/vscode-neocore/src/extension.js
node Tools/vscode-neocore/tests/extension_regression.js Build/neocore/bin/Release/neocore.exe
python Tests/debug_adapter_regression.py Build/neocore/bin/Release/neocore.exe
python Tests/lsp_editor_regression.py Build/neocore/bin/Release/neocore.exe
```

The extension regression runs the console against missing and invalid schemas,
checks error reporting and retry, and verifies recovery for open documents.
It also compares launch files before and after JSONC insertions and rejected edits.
The protocol suite covers framing, Unicode, compiler diagnostics, signature help,
hover, modules, struct inspection, stepping, coroutine yields, faults, output
ordering, fragmented requests, diagnostic deadlines, breakpoint changes during
execution, pause and disconnect.
NeoScript's `.ns` adapter is not a fallback for unsupported `.nc` programs.
