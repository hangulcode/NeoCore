# Typed sample migration

The runner is `neocore`. This checkout contains the typed samples and tests;
the original `.ns` console and corpus are maintained in the
[NeoScript repository](https://github.com/hangulcode/NeoScript).
These examples use executable paths relative to the repository root:

```powershell
Build/neocore/bin/Release/neocore.exe --run delegate
Build/neocore/bin/Release/neocore.exe --run callback
Build/neocore/bin/Release/neocore.exe --debug --run module
```

`--run` supplies the sample's declared host bindings, drives suspended execution,
and checks host-observable results where needed. `--file` is the general `.nc`
runner and does not implicitly declare the sample's `Host` or `g_sData` objects.
Only `callback` registers `Host.mul`, and only `map_callback` registers the
`g_sData.Transform` getter and setter. Other samples compile without a host schema;
their assembly listings contain no sample host-binding globals.

With `--file`, the console keeps calling `Resume` while the program is
suspended. A long `sleep` or repeated `sleep(0)` calls can span any number
of resumes. A program that keeps suspending indefinitely needs to be stopped
by the user or the calling process.

`--run`, menu samples, `--smoke` and `--run-all` allow up to 30,000 calls
to `Resume` per sample. A sample still suspended after the last call fails.
The console waits one millisecond before each resume. Elapsed time varies
with the platform and scheduler.

`--check` compiles without executing the source. `--emit-backend` also resolves
imports but its output still needs the frontend's typed IR metadata.

## Console menu and command-line modes

Starting `neocore` without arguments, or with only `--debug`, opens the interactive
menu. The native Visual Studio console project's F5 arguments enable `--debug`
and pass its script directory through `--sample-dir`, so sample runs include runtime
source locations. A sample can be selected by name
or number and another sample can be run without restarting the console. Invalid
input returns to the prompt; end-of-input exits normally.

The original sample numbers 0 through 20 are retained, including `0` for `hello`
and `1` for the manual `performance` workload. The appended entries are
`21 fibonacci`, `22 structs`, `23 vectors`, `24 particles`, `25 https`,
`26 math`, `27 json`, `28 jobs`, and `29 enums`. Run `neocore --run enums`
to see a typed switch and a JSON round trip that preserves an unlisted state code.
The math sample covers scalar, color, random, vector,
and Quaternion functions. The JSON sample shows typed struct and collection
round trips; see [JSON](JSON.md) for schema validation rules.
Use `r` to repeat the last sample, `list` to display the menu again, and `q`, `quit`,
or `exit` to leave. Because `list` is a menu command, select the list sample by its
number (`6`) or run `neocore --run list`.

Use `--sample-dir <directory>` to select the directory containing the `.nc` sample
files. The option applies to the menu, `--run`, `--smoke`, `--run-all`, and
`--debug-smoke`, and may appear before or after the command. Relative paths use the
current working directory. An explicit path takes precedence over automatic
discovery; a missing sample produces a file-read error without falling back to a
different directory. `--file` and `--check` continue to use their own file paths.

Without `--sample-dir`, lookup searches ancestors of the current working directory
and executable directory. The executable embeds no source-checkout sample path.
For an out-of-tree build or copied executable, pass the path at runtime or deploy
the samples in a nearby `scripts` directory. Visual Studio launch settings pass
the source sample directory as an argument; they do not compile it into the binary.

```powershell
neocore --sample-dir "path/to/scripts"
neocore --sample-dir "path/to/scripts" --smoke
neocore --run hello --sample-dir "path/to/scripts"
```

| Command-line mode | Menu command | Behavior |
| --- | --- | --- |
| `--list` | `list` | Display sample numbers, names, and commands without running samples |
| `--run <name-or-number>` | Sample name or number | Run one typed sample and its host checks |
| `--run-all` or `--smoke` | `all` or `smoke` | Run the offline functional samples; skip `performance` and live `https` |
| `--debug-smoke` | `debug-smoke` | Run the functional samples with debug information and verify a runtime error's source file and line |
| `--compiler-error-regression` | `compiler-errors` | Compile 24 typed acceptance/rejection cases without executing their programs |
| `--bench-check` | `bench-check` | Check the nine console workloads with 54 reduced, untimed calls |
| `--bench` | `bench` | Run the original nine console workloads converted to typed source, with timing |
| `--pooltrim-check` | `pooltrim-check` | Check reduced memory-pool reclamation and per-call page limits without measuring execution time |
| `--pooltrim` | `pooltrim` | Run manual memory-pool allocation, reclamation, hold-time, and incremental-trimming diagnostics |

`--debug-smoke` checks functional behavior and source mapping. It does not test
breakpoints, stepping, debugger variable inspection, or the debugger protocol.
The typed compiler-error cases likewise do not replace or claim equivalence with
the inherited dynamic-language compiler-error corpus.

`--bench` and `--pooltrim` are manual modes, excluded from smoke runs. Pool trimming
uses `CollectGarbage()` and reads `GetCollectionStats().lastTrimmedBytes` after
each call. The manual mode times the combined call and includes allocation
loads and a hold-time wait. `--bench-check` exercises the same nine workload sources with
small inputs and checks their results without measuring performance. The typed map
workloads read existing keys with `m[key]`. For an optional read, test the
result of `m.try_get(key, out value)` and supply a fallback if it returns false.

`--pooltrim-check` uses smaller allocations and a short hold-time wait to check
forced, delayed, and incremental reclamation. It also drains a detached
cycle in several calls and checks that deferred destruction releases a wide
record list over multiple steps. The `cycle` sample reports how many collection steps
its graph needed. It does not measure trimming time or
run the manual mode's idle-call timing loop. Both untimed check modes also accept
`--debug`.

The `--debug`, `--asm`, `--stats`, and `--flush` options may appear before or after a command.
For example:

```powershell
neocore --file Samples/neocore/scripts/fibonacci.nc --debug --asm --stats
neocore --flush --file simulation.nc > progress.log
neocore --debug --compiler-error-regression
neocore --bench-check
neocore --pooltrim-check
```

`--flush` makes script `print` output visible immediately in a redirected file or pipe.
By default the console uses normal stream buffering.
Before reporting success, the console flushes standard output and checks
for earlier write failures. For example, if a redirected file runs out of
space, `--file` and `--check` report `cannot write standard output` on
standard error and exit with code 1. The check runs when the command ends,
even with `--flush`. A failed command keeps its own diagnostic and exit code.
`--emit-backend` retains its specific write error. LSP and DAP handle
their own protocol streams.
`--asm` prints the compiled bytecode diagnostics. For `--file` and `--run`,
`--stats` prints an `[OBJECTS]` row for each object kind created in the VM
before teardown. Each row shows created, destroyed, pending and outstanding
counts. Outstanding includes pending objects. After destroying the program
and sample host, the console prints process-wide `[ALLOC]` totals. Pools
can retain capacity after returning all objects. `--file` paths remain relative to the current
working directory unless an absolute path is supplied.

By default, each file import resolves beside the file that imports it.
Pass `--lib-path <directory>` once to load all file modules from one directory.
Relative paths start at the process working directory. The entry file and
`--host-impl` keep their explicit paths. Their imports, nested imports and
job workers all use the selected directory. If a module is missing or
unreadable there, loading fails immediately.

```powershell
neocore --file App/main.nc --lib-path Lib
neocore --lib-path "D:\Shared Scripts" --check App/main.nc
neocore --lsp --lib-path Lib
```

The option also applies to `--emit-backend` and `--run`. For example, the
first command reads `import tasks;` from `Lib/tasks.nc` even if another
`tasks.nc` is next to `App/main.nc`.

On Windows the console lowercases source paths by default. Run
`neocore --preserve-path-case --file MyGame/Main.nc` for case-sensitive
directories. The same flag works with `--check`, `--emit-backend`, `--dap`
and `--lsp`. It applies to imports and worker modules without changing the
[single-path resolution rule](StaticTyping.md#script-modules).

`--dap` runs the typed stdio debugger adapter: breakpoints, stepping, call stacks,
variables, evaluation and exception details use original `.nc` source locations.
The adapter waits for input while stopped and applies breakpoint changes
between execution slices. An empty `setBreakpoints` list clears only the
requested source file.

On Windows you can run `neocore --file W:/main.nc` on a `subst` drive or
use `neocore --file D:/app/main.nc --lib-path W:/` for just the modules.
Use the same drive and directory spelling for each file in the editor.
The [editor tools](StaticTyping.md#script-modules) still exclude projects
opened through junctions or symbolic links.

The debugger accepts `libPath` in its launch request. Combining `--dap` with
`--lib-path` produces a usage error. In VS Code, `neoCore.libPath` sets the
editor directory and the default for debug launches. A launch override
affects that run alone. The adapter accepts the same `--host`, `--host-impl`
and `--resource-root` options as the console. See
[Debug a script host](HeadlessHost.md#debug-a-script-host).

`--lsp` supplies typed completion, hover, signature help, Go to Definition,
document symbols and diagnostics. It reads unsaved changes in open modules
and waits for input until the [next diagnostic deadline](EditorAnalysis.md#diagnostic-scheduling-and-file-changes).
The [NeoCore VS Code extension](../Tools/vscode-neocore/README.md) uses these
services. Separate protocol tests cover both adapters.

The following inherited modes are explicitly rejected with a diagnostic and a
nonzero exit status:

| Mode | Remaining work |
| --- | --- |
| `--globals` | Names alone cannot define static globals. Use `--host host.json` for a typed schema and optional `--host-impl fake.nc` implementations; see [HeadlessHost.md](HeadlessHost.md). |
| `--v2smoke` | The inherited dynamic VM/embedding regression command has no equivalent typed console suite. Typed CTest/API regressions cover their own contracts separately. |

Successfully running the smoke command does not certify those unsupported services.
The dynamic NeoScript console and tests are no longer distributed in this checkout.

## Console examples

All typed sources are in [Samples/neocore/scripts](../Samples/neocore/scripts).
The legacy misspelling `contailer` is retained as the sample name.

| Original example | Typed counterpart and behavior |
| --- | --- |
| hello | Explicit declarations, functions, loops, printing |
| string | UTF-8 length, substring, search, splitting, replacement |
| list | Homogeneous lists, mutations, removal, sorting |
| map | Nested typed maps and a typed comparison callback |
| contailer | Nested lists, sets, typed iteration and set algebra |
| callback | C++ calls exported `Sum`; script calls declared `Host.mul` |
| map_callback | Declared Vector3 `g_sData.Transform` getter and setter |
| 9_times | Exported typed multiplication-table function |
| slice_run | Instruction-budget suspension and result after repeated Resume |
| time_limit | Bounded exported call, sleep and result after Resume |
| divide_by_zero | Expected runtime error checked by the sample runner |
| delegate | Named function values, anonymous functions, reassignment and captures |
| coroutine | Signature-bound creation, resume, yield and sleep |
| module | Typed mod1/mod2/dump imports and separately checked source compilation |
| http | Deterministic injected GET/POST transport; no external network |
| regex | Typed match/search/replace, including null search results |
| time | UTC round trips, TimeSpan and Stopwatch |
| performance | Full workload preserved; compilation only in automatic tests |
| regression, literal_totype, cycle | Typed compiler, literal-conversion and cycle checks |

Heterogeneous collections are expressed as structs or nested homogeneous
collections. Recursive dynamic `dump` is replaced by typed string-map and integer-list formatters.
The module example's source-string execution goes through `Program::Compile` and
an exported signature; it does not expose the untyped `system.load`/`pcall` path.

The original dynamic-language rejection cases and heterogeneous graphs are not
silently accepted by the static frontend. Typed counterparts do not imply a
line-for-line conversion of the original stress corpus. That corpus remains in
the NeoScript repository rather than maintaining a second dynamic build here.

## HTTP and HTTPS

`CompileOptions::httpTransport` installs the existing cancellable transport
interface. The core does not link an HTTP implementation. `--run http` uses an
offline test transport and validates callback counts, data, headers and
`status_code()`. The [loopback regression](../Tests/http_console_regression.py)
checks status codes for successful, redirected and error responses and a
transfer interrupted after headers. It also exercises polling on a delayed
response. The console resumes suspended HTTP waits like `sleep`. Game loops
can [poll from their update function](API.md#processing-responses-each-frame)
to keep the same instance available between responses.

The checked-in Visual Studio console project links the existing libcurl transport.
Its live HTTPS example is:

```powershell
Build/Windows/bin/x64/Release/neocore.exe --file Samples/neocore/scripts/https.nc
```

For CMake, install a compatible libcurl and configure
`-DNEOCORE_CONSOLE_HTTP=ON`. CMake leaves this optional dependency off by default;
without it the live HTTPS example reports an unconfigured transport. TLS checks
remain enabled. Live network availability is not an automated regression assertion.

## Optional cleanup diagnostics

Use `neocore --check file.nc --warn-unused` to report unreferenced file-scope
constants, globals and functions across the import bundle. It does not inspect
locals or parameters, remove code, or turn warnings into compilation errors.
Without the flag, the additional analysis is skipped. See
[the warning rules](HeadlessHost.md#optional-unused-declaration-warnings) for callback,
export and multiple-entry limitations.

## Modules and execution limits

For white-box tests, `--entry-private-access` permits only the file passed to
`--file` or `--check` to access private declarations through imported module aliases.
Imported modules and host implementations retain normal visibility. The flag is
console-only; see [the entry-access rules](HeadlessHost.md#entry-only-private-access-for-tests).

`CompileOptions::moduleLoader` resolves module names to `.nc` source and a canonical
source name. The compiler checks the complete bundle, respects `public` visibility,
rejects cycles and preserves import-site initialization order. The
[fixed single-path rule](StaticTyping.md#script-modules) selects one directory.
With the default settings, keep `mod1.nc`, `mod2.nc` and `dump.nc` beside
`module.nc`, and `jobs_worker.nc` beside `jobs.nc` when packaging samples.
Use `--lib-path` in the console or `libPath` in a [VS Code launch
configuration](../Tools/vscode-neocore/README.md#debugging) to select a
single directory for the run. Hosts can provide a
virtual or application-specific loader.
With debug information enabled, structured runtime errors report locations
in the originating module.

`CreateInstance` and `Reset` complete global variable initialization without
suspending. Use [`Run(limits)`](Embedding.md#suspension-and-lifetime) to limit
top-level statements and dynamic initializers. `Call(name, arguments, limits)`
limits the exported function only. Any pending top-level code that it starts
runs without a host limit. `Resume(deltaTime, instructionBudget)` sets the next
slice's instruction budget. Zero means unlimited. The time slice renews on
resume and expiration returns `Suspended`. Cooperative sleep
uses wall-clock time. A suspended result must be resumed before another call begins.
These adapters keep the existing shared program, instance workers and context pool.

## Benchmarks, mini game and Unity

The eight-case `bench.nc`, `bench_dense.nc`, `bench_call.nc` and `mapbench.nc` are
typed counterparts of the inherited benchmarks. Their `check.nc` or `*_check.nc`
files exercise reduced inputs with checksums and no timing. Automatic tests compile
the full workloads but do not run them as performance measurements.

The [typed mini game](../Samples/neocore/minigame/README.md) declares
`Entity`, `GameObject` and `Mover` in one host schema. Its three instances
share one program. An update casts `this` to `Mover` and skips movement if the
cast fails. The sample checks inherited members, suspension and event ownership.
Motion mode runs two instances and records 120 updates for offline replay.
Both modes retain private callbacks
with the caller's instance ID and collect once per shared runtime per frame.
The CLI regression exercises deferred list release during motion and at teardown.

The [Unity package](../Unity/NeoCore/README.md) includes `.nc` examples, typed C ABI,
C# ownership/status wrappers, static host schemas, an importer and instance-based
execution. Vectors, typed collections/structs, retained callbacks, modules, HTTP,
JSON and serialized programs use checked boundaries. C ABI and managed P/Invoke
checks can run without an Editor license; actual Editor/PlayMode/domain-reload
execution requires a licensed Unity Editor.

## Current migration verification (2026-10-31)

This snapshot covers the typed distribution after removing the duplicated NeoScript
console, sample/test corpus, Unity package and VS Code extension. The shared VM
implementation remains because NeoCore executes on it.

- Windows Release CTest: 65/65 passed.
- Windows Debug selected regressions: 11/11 passed; this is not a full Debug CTest run.
- Linux strict C++11 build and CTest: 63/63 passed.
- Typed DAP/LSP protocol regression: 62 checks, no failures; the VS Code extension
  regression also passed using the real NeoCore executable.
- Compile definitions and compact arrays: 78 functional checks passed, including
  debug/non-debug execution, source mapping, modules, image values and narrowing.
- Native Windows Release and Debug functional smoke: 24 offline samples passed in
  each configuration. The mini-game acceptance check passed.
- The local HTTP console regression passed all six cases using typed `.nc` scripts.
- Managed P/Invoke checks passed, and managed integration compiled against actual
  Unity Editor assemblies. This does not establish an Editor/PlayMode run.
- Actual Unity Editor/PlayMode execution was blocked by the unavailable license.
  iOS binaries were not built in this environment.

These are functional/build checks. No performance benchmark or live-network result
is claimed by this migration. Earlier snapshots below retain their original scope
and must not be used as current test totals.

## Console menu validation before legacy cleanup (2026-10-31)

This snapshot includes the former dynamic backend suite. Its total is historical;
run the current typed CTest configuration for the post-cleanup test list and results.

- Native Windows Debug x64 build: no warnings or errors; all 31 CLI scenarios passed.
- Windows Release CTest: 95/95 passed, including the new console regressions.
- Linux console build and four CLI/module/compiler-diagnostic CTests passed.
- Internal-symbol, host-binding and menu regressions also passed on Linux.
- Strict Android NDK C++11 syntax checks passed for the console and diagnostics.
- Functional smoke: 24 offline samples; typed compiler diagnostics: 24 cases.
- Nine benchmark workloads passed 54 reduced, untimed calls. Reduced pool-reclamation
  checks passed with and without debug information.
- Negative module/particle assertion tests verified that false results fail the
  sample command instead of being reported as successful.

Full performance benchmarks, timed pool diagnostics, and live HTTPS requests were
not run for that snapshot. The current supported modes are described above.

## Earlier sample migration validation (2026-10-31)

This snapshot predates the console menu and CLI-parity additions above; it does
not record validation of those additions.

- Windows Release and Linux CTest: 92/92 passed on each platform.
- Windows Debug CTest: 91/91 passed, excluding the inherited
  `neoscript_host_argument_buffer_regression` STL-proxy allocation-count test.
- Checked-in Visual Studio Release x64 solution: library, console and mini game built;
  module, coroutine, HTTP and original-motion modes executed successfully.
- Native console HTTPS request succeeded with the existing libcurl transport.
- Strict Android NDK C++11 syntax checks passed for the changed core and console code.
- Typed Unity C smoke and actual managed P/Invoke smoke passed. Unity-facing C#
  compiled against the installed Editor API with no warnings or errors.
- Actual Unity PlayMode/domain-reload execution could not start because the installed
  Editors lacked a valid license. The prepared check remains available once licensed.

Full performance workloads were compiled only; reduced checksum suites were run.
No performance benchmark results are claimed by this migration.
