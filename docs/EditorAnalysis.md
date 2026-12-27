# Editor analysis

The [frontend API](../NeoSource/NeoCoreCompiler.h) supplies completion items,
hover text, call signatures, definitions and document symbols for embedded
editors and the console language server.
[NeoCoreEditor.cpp](../NeoSource/NeoCoreEditor.cpp) resolves candidates from
the same declarations used for type checking. The server handles transport,
file overlays, position conversion and presentation. The four
[feature requests](editor-analysis-requests.md) share this implementation.

## Query a document

```cpp
#include "NeoCoreCompiler.h"

NeoCore::StaticEditorDocument doc;
doc.Open("map<string,int> m; m.keys().", 1);
NeoCore::StaticEditorInputs inputs;
NeoCore::StaticEditorContext result;
doc.Analyze(doc.Text().size(), false, result, inputs);
const auto& receiver = result.receivers.at(result.words.size());
std::string type = receiver.type;
const auto end = doc.Text().size();
doc.Change(end, end, "append(", 2);
doc.Analyze(doc.Text().size(), true, result, inputs);
std::string signature = result.signature.detail;
```

The first query returns `list<string>`. The second returns
`void list.append(string value, int index (optional))`. Use
`AnalyzeStaticEditor(source, cursor, {}, signatureHelp, result, {}, inputs)`
for a fresh analysis. Existing calls with just the predefined type names and
optional imported function results still work.

- Pass UTF-8 byte offsets in the original source. Each result owns its strings.
  A receiver key counts tokens up to and including the dot in `words`.
  `type` preserves generic arguments and the distinction between `array`
  and `array32`. `methodOwner` and `excludedApiFlags` retain the API filter.
- For completion and hover, pass `false`. Read `candidates` and `hover`.
  Each candidate has a name, kind, display detail and any parameter labels.
  Kinds use the numeric values of LSP CompletionItemKind.
- For signature help, pass `true`. Read `signature.detail`,
  `signature.parameters` and the zero-based `activeParameter`. An empty
  signature name means there is no known call. In `m.try_get("id", ` the
  active parameter is 1 and its label is `out int value`.
- A comma inside a lambda return type does not advance the enclosing
  call's active parameter. In `Apply(fn()->map<int,int>{return {0:7};}, `
  the active parameter is `1`. Nested types such as `list<map<int,int>>`
  follow the same rule, even while the call is incomplete.
- Signature help also covers `array<T>`, `array32<T>` and `set<T>` constructors.
  For example, at `array<float>(16, ` the active label is `float fill = 0.0`.
  A set accepts an optional `list<T>` initializer. Closing a nested constructor
  restores the enclosing call's signature.
- Incomplete calls, indexing and field chains use the types that can be
  established at the cursor. An unknown inner call hides the outer signature.
  Comments suppress results. Strings suppress completion except for
  [host event names](#host-and-module-inputs). Signature help keeps the
  enclosing call. An unfinished quote ends at the
  line break for editor queries. An unknown character or malformed numeric
  token has no inferred type and scanning continues. An unclosed block
  comment still covers everything through the end of the document.
- For an indexed expression, the editor uses the element type of `array`,
  `array32` or `list`, or the value type of `map`. This rule applies to
  reads and assignment targets. Other types, including sets, coroutines
  and native objects, provide no receiver type after `[index]`.
- In `Make().tag.` and `rows[0].tag.`, the editor looks up `tag` on the
  preceding value. If that field is unknown, a local variable, module or
  enum named `tag` cannot supply completion, hover text or a call signature.
  A known field uses its declared type even when a local shares its name.
- An assignment expression has the declared type of its destination.
  For example, `(s = "abc").` offers string methods for a `string s`,
  and `(items = []).` keeps the element type of `items`. This also works
  for structure fields, indexed list and map entries, and host properties.
  Assigning a derived object to a base variable exposes the base members.
  A write-only host property allows help on the result of `=`. Reading it
  directly or using a compound assignment requires a getter. An unknown
  destination stays unresolved even when the right-hand side has a known type.
- When both branch types are known, a conditional receiver uses the
  [compiler's result type rules](StaticTyping.md#control-flow). With a
  `string` variable `s`, both `(ready ? s : null).` and `(ready ? null : s).`
  offer string methods, hover text and call signatures. A derived host
  object paired with its base exposes the base members. An unresolved
  branch or two incompatible types leave the receiver unknown.
- While typing the first branch, you can request completion and signature
  help before writing the colon or the second branch. For example, with
  `list<string> words`, `ready ? words[0].` offers string methods and
  `ready ? words[0].upper().find("a", ` shows the `start` parameter.
  This works inside nested conditionals too. The editor leaves the type
  of the whole conditional unknown until both branches can be resolved.
  Compilation still requires the colon and both expressions.
- An immediately invoked lambda and an indirect call through a named
  function value both expose members of the declared result. For example,
  `(fn()->string { return "abc"; })().` offers string methods. So does
  `(ready ? A : B)().` if both functions have type `fn()->string`.
  The analyzer checks the full [function type](StaticTyping.md#function-values-and-closures)
  before combining branches. If parameter types differ, a shared return
  type alone is insufficient. A function value needs a call before its
  result members are available.
- An unfinished member or argument list can precede another statement.
  For example, with `list<string> words` in scope, `words[0].` still offers
  string methods above `if (ready) { }`, `print(ready);` or a declaration.
  At `words[0].sub(1, ` the active parameter remains `count`. A method name
  on the next line can still complete the expression. Calls also accept
  multiline arguments, including `out` variables, lambdas and constructors.
  This recovery applies only to editor queries. Compilation still requires
  a complete expression and the usual delimiters.
- With a host global named `this`, typing `this.` or `this.Pos` above
  `GameObject node = this;` still offers `Position` if the host declares it.
  The next statement declares `node` as a `GameObject`, so `node.` also offers
  its members. Hover on `this.Position` works before a call on the next line.
  A qualified type from an import can still span lines. For example, after
  `import labels as p;`, a line break after the dot or before `item` in
  `p.Label item;` preserves the declared type.
- While editing an `if`, `else if`, `while`, `for`, `foreach` or `switch`
  header, completion and signature help use expressions already parsed.
  For example, `if (words[0].` offers string methods for a `list<string>`,
  and `while (words[0].sub(1, ` shows the second parameter. A range can
  still lack a comma, either bound or the step, and `switch` can lack its
  opening brace. An automatically inserted `)` also works in these cases.
  A loop variable enters scope in the body. An explicit block still serves
  as the body when the closing `)` is missing. Without that delimiter or
  an explicit block, the next statement stays in the surrounding scope.

## Go to Definition and document symbols

`StaticEditorDocument::Definition(cursor, location, inputs)` looks up the
identifier under the cursor or immediately before it. A successful lookup
returns the half-open byte range of the declared name. An empty
`location.sourceName` means the current document. The lookup uses the same
scope and receiver types as completion. In this example, each occurrence of
`id` in the return expression has a different destination.

```c
struct Row { int id; };
int Read(Row row) {
    int id = 1;
    return row.id + id;
}
```

The first name leads to the field in `Row`. The second leads to the local
declaration in `Read`. Function parameters, lambda parameters, loop variables,
constants, globals, functions, types and enum members also have source
locations. Comments, strings, built-ins and unresolved names produce no
location. A missing member never falls back to a global of the same name.

For imported symbols, set `ModuleEnumHints::collectDefinitions` before
`BundleModules` and pass the hints in `inputs.modules`. Public declarations
retain their original file and offset. An import name or alias leads to the
start of its module. A field reached through an imported return type leads
to its declaring module even when the current file imports it indirectly.

`DocumentSymbols(inputs)` returns a reference to the document's cached list
in source order. Read it before changing the document or its environment.
The outline contains functions, global variables, constants, structs and
enums. Fields and enum members are children of their types. Each symbol has
a declaration range `[begin, end)` and a name at `nameBegin`.

The console advertises `textDocument/definition` and
`textDocument/documentSymbol`. It converts the ranges to UTF-16, uses open
buffers before disk files and returns `null` or an empty list for stale
document versions. Clients that advertise `hierarchicalDocumentSymbolSupport`
receive nested `DocumentSymbol` objects. Other clients receive a flat
`SymbolInformation` list with container names. Find References and Rename
are still pending.

## Host and module inputs

Set `inputs.host` to a read-only [HostSchema](HostBindings.md). The analyzer
copies its type registry and follows registered globals, readable properties
and method results. For example, if `Find` returns `GameObject` and `Name` is
a string property, `Services.Scene.Find("Tree").Name.` offers string methods.
For a native receiver, the member list includes bindings declared on its
ancestors. The analyzer uses the schema type hierarchy. It needs no live
host object, VM, getter or binding callback. While recovering
from a conflicting declaration, the editor prefers the local type. The
compiler still rejects declarations that hide host globals.

Member completion and hover include properties that have only a setter.
For example, `int button.Color (write-only)` gives the setter's value type.
It carries the setter binding ID. A property with a getter appears once
with its getter ID. Accessing `button.Color.` still requires a getter.

For [event registration](HostBindings.md#typed-event-registration), type
`button.AddEvent("` to see the registered names and their callback types.
The first argument must be a string literal. Both quote styles work.
The receiver's static type and registration method determine the list,
including inherited events. A custom method such as `button.On(` has its
own list. Ordinary strings, other arguments and comments stay silent.

When `eventName` is true, candidates have kind `Event` (23). Each item
carries the event binding ID, the callback type in `detail` and an escaped
`name` ready for insertion. Replace `identifier` starting at
`cursor - prefix.size()` in UTF-8 bytes. This preserves both quotes and
the callback. In an unfinished string, replace only the text up to the cursor.

Signature help and hover use the receiver type, registration method and first string
literal to look up the callback. For example, if `OnText` accepts a string,
`button.AddEvent("OnText", ` shows `fn(string) -> void callback`, regardless
of the order in which events were registered. The editor decodes escapes
and checks inherited events with the same rules as the compiler. Until the
name resolves, the second parameter is simply `callback`. The completion
list contains one entry per registration method with no event binding ID
until a specific event is known.

For an import-aware query, set `ModuleEnumHints::sourceName` to the edited
file's canonical name. Pass the hints to [BundleModules](../NeoSource/NeoCoreModules.h)
and set `inputs.modules` to the resulting object. Resolve imports from open
buffers before reading disk. Rebuild the hints after changes to imports or
dependencies. A partially edited source may have usable hints even when
bundling reports a diagnostic. Supply external enum member lists separately
through `inputs.predefinedEnums`.

When an imported file has an unterminated string or mismatched delimiters,
the editor retries declaration analysis on that file's current text. It
skips function bodies and can resume at a later `public` or `import`
declaration if a closing brace is missing. This keeps readable public
signatures and fields available even on the first edit. Renames appear
without waiting for the file to compile. A broken declaration can still
prevent recovery of later names. The original diagnostic keeps its file,
line and column. Bundling still fails and the compiler never uses the
recovered tokens to generate code.

For `import labels as p`, completion on `p.` exposes public functions,
variables, constants, structures and enums. The editor preserves parameter
names and defaults, follows `p.IDs().` through the public return type, and
offers fields on a variable of type `p.Label`. When `p.IDs` is used as a
function value, the analyzer also needs its public parameter types. Direct
calls can use the return type alone. Registered APIs preserve `out` labels.
[User-defined functions](StaticTyping.md) still reject `out` declarations.

### Types from indirect imports

Suppose `hero.nc` imports `stats as s`, declares a public structure `Hero`
with a field `s.Stats data` and returns `s.Stats` from its public `Get()`
function. A caller with only `import hero;` gets the following results.

| Expression | Editor result |
| --- | --- |
| `hero.Hero h;` followed by `h.` | Includes `stats.Stats data` |
| `h.data.` or `hero.Get().` | Fields of `Stats`, including `hp` |
| `stats.` or `s.` | Neither name is in scope |

The displayed name identifies the originating module. To write a type
name or access that module's functions or enum members, import the module
directly. With `import stats as st;` the editor displays `st.Stats`.
Multiple aliases for one resolved file share a type identity. The first
direct alias is used in dependent signatures. A file path distinguishes
indirect modules with the same name or a name that conflicts with a direct
alias.

The editor follows public types referenced by fields, globals, function
parameters and results, including nested collection and function types.
It queues each reachable indirect structure once, even for recursive
fields such as `list<Node>`. The resolved source file and declaration
identify the type. `ModuleEnumHints::indirectNames` maps bundle-local keys
to display names and `indirectStructures` supplies their fields. These
keys are internal to one set of hints. A change to an indirect field or
display name invalidates the document even if direct signatures are
unchanged.

## Reuse and invalidation

Use one document per project and URI, with serialized access. Keep the input
objects alive for their use by that document. Increment `inputs.revision` or
call `Invalidate()` after in-place schema, module or predefined enum changes.
The document also detects replaced input pointers and changes to host binding
and global counts. Destroy the document on close. `Open` resets its contents,
analysis state and counters.

1. The first query builds a token table, comment ranges, declarations, type
   registry and syntax tree. Further queries at that version share the tree
   and look up the enclosing top-level statement and visible declarations.
2. `Change(begin, end, replacement, version)` replaces the half-open byte
   range. It rejects stale versions, reversed or out-of-bounds ranges and
   offsets inside UTF-8 sequences. Supply complete text on resynchronization.
3. A change confined to a known member name can keep the unfiltered candidate
   list. For `math.` → `math.s` → `math.si`, the next completion filters
   this list without parsing. For a resolved variable such as `s.`, the
   cached result retains the same `receivers` entry as a fresh analysis,
   even when recovery uses the variable declaration to find the type.
   The optional `memberEdit` output reports this path. Moving outside the
   edited name or requesting a signature, definition or outline after the
   edit rebuilds the tree on demand. Uncertain edits, changed declarations and dependency
   invalidation discard cached results.
4. `Stats()` reports full parses, tree reuses and candidate list reuses.
   Asynchronous callers should discard results when the source version or
   dependency revision has changed.

## Diagnostic scheduling and file changes

The server checks a document when it opens. It applies full text replacements
and ordered UTF-16 range edits immediately. Each affected open document has
one pending check, due 120 ms after its last change. Further edits replace
that check. Closing a document cancels its check and restores the disk version
for importers.

The server groups diagnostics from all open roots by normalized source path.
For example, `file:///e:/src/m.nc` and `file:///e%3A/src/m.nc` identify the
same module on Windows. When the module is open, the server publishes the
combined diagnostics using the editor's exact URI and document version.
Closing it restores the file URI without a version if an importer still
reports errors. Changing the URI spelling alone cannot clear an error.
The same [path case rules](StaticTyping.md#script-modules) apply to imports
and diagnostics, including `--preserve-path-case`.

The server waits for input or the earliest pending check. With no pending
checks it waits indefinitely for input. A new edit moves the affected
document to the back of the queue, so the next deadline is available without
scanning the open files. A partial request keeps its original framing state
across checks. For example, if a client sends a header and stops halfway
through the body, the server can publish diagnostics and finish reading the
request later.

The [stdio adapter](../Samples/neocore/ConsoleTooling.cpp) uses `poll` with a
deadline on POSIX. On Windows it starts a helper thread on demand to read
from an empty synchronous pipe during a timed wait. The helper handles one
requested chunk at a time. A diagnostic deadline leaves that read pending.
The session thread owns all message parsing, document state and responses.

The server handles queued input before starting a check and checks for
requests between documents. Completion, hover, signature help and navigation
can therefore arrive before diagnostics for the same version.
When a query needs fresh module declarations, the server prepares the bundle
once and reuses it for the pending check. A subsequent change discards that
bundle. A member prefix edit can still reuse the existing candidates.
Each check compiles the full
affected bundle on the server thread. A running check finishes before the
server processes more requests.

The VS Code extension watches `**/*.nc` in the workspace. Other clients can
send `workspace/didChangeWatchedFiles` notifications for file creation,
modification and deletion. For each direct or transitive import, the server
tracks the [single selected path](StaticTyping.md#script-modules), including
a missing file that may be created later. It schedules checks for open
documents that depend on a changed path. An open buffer takes precedence
over disk events at that same path. Watchers outside the workspace
must be supplied by the client. The extension discards stale responses
and restarts the session on workspace folder or NeoCore configuration changes.

## Verification

The `neocore_editor` CTest compares full and cached analysis, including cursor
moves, prefix edits, types, signatures, active parameters and navigation.
The LSP, headless host and VS Code regressions cover protocol behavior, overlays,
schema traversal, UTF-16 ranges, edit bursts, external changes and late responses.
The input tests cover rescheduling, fragmented headers and bodies across
diagnostic deadlines, and shutdown with an open or closed input pipe.

### Long-document measurement

The optional `neocore_editor --measure-full` and
`neocore_editor --measure-cached` modes run the same sequence on a document
with 1,000 functions and an initial length of 48,950 UTF-8 bytes. Each cycle
queries a map, its second call argument, and the prefixes `math.`, `math.s`
and `math.si`. Twenty cycles produce 100 requests. Returning to the map
after the prefix edits triggers a fresh parse.

| Analysis mode | Full parses | Tree reuses | Prefix reuses | p50 | p95 | Peak working set |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Fresh per request | 100 | 0 | 0 | 3.915 ms | 4.141 ms | 11.01 MiB |
| Document reuse | 20 | 40 | 40 | 0.082 ms | 3.515 ms | 11.08 MiB |

Measured locally on Windows x64 using Clang 23.1.8, Release, IPO off.
The same executable ran in fresh processes in full, cached, cached, full
order three times. The table reports the median of six runs per mode.
Each run times just the analysis call with a steady clock. Source edits,
transport, compiler diagnostics and UI work are outside the interval.
Process peak working set was sampled with Windows GetProcessMemoryInfo
every 4 ms. Both modes peaked near 11 MiB. These single-document results
do not estimate the memory cost of keeping many documents open.
