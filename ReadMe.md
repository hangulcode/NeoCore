# NeoCore — statically typed scripting

NeoCore is an independent scripting-language project derived from
[NeoScript](https://github.com/hangulcode/NeoScript). It includes its own VM derived
from NeoScript and adds explicit variable types, C-style function declarations,
and compile-time checking.

**Using NeoCore and NeoScript in the same process is unsupported.**
See the [host integration rules](docs/Embedding.md#embedding-neocore).

**NeoCore source files use `.nc`.** Dynamic `.ns` samples and regression fixtures
remain in the separate NeoScript repository. NeoCore's editor protocols compile
through its static frontend; they do not accept dynamic NeoScript source.

**[Language design and implementation status](docs/StaticTyping.md)** ·
**[Typed host bindings](docs/HostBindings.md)** ·
**[Host schemas and headless execution](docs/HeadlessHost.md)** ·
**[Converted samples and run commands](docs/SampleMigration.md)** ·
**[Source repository](https://github.com/hangulcode/NeoCore)**

## Why NeoCore

NeoCore started from NeoScript to pursue higher execution performance and more
reliable scripts through static typing. Its compiler resolves types, function
signatures, member access, and applicable operations before execution, which moves
detectable errors to compile time and removes repeated runtime type checks and name
lookups. Automatic memory management remains: managed values and containers keep
reference counting and cycle collection, and hosts control the collection safe points.

- **Compile-time contracts:** explicit types, function signatures, value semantics,
  and host schemas make invalid operations diagnosable before a script runs.
  Unsupported features fail explicitly instead of silently becoming dynamic.
- **Efficient execution:** resolved types become dedicated VM instructions.
  Performance claims must come from paired measurements, not from static typing alone.
- **Safe host integration:** member names and signatures resolve during compilation;
  object IDs and capabilities are validated during execution. Engine objects remain
  owned by the host.
- **Defined behavior:** evaluation order, numeric rules, value/reference semantics,
  and useful error locations are preserved as the compiler and VM evolve.
- **Portable embedding:** a bytecode VM with a C++11-compatible core and a clear
  boundary between the scripting language and its host engine.

## Current state

The frontend checks scalar/vector declarations, [enums](docs/StaticTyping.md#enums),
structs, typed arrays, nested lists/maps, sets, typed function values and closures,
named functions, calls and returns, including forward calls and recursion.
It rejects `var`, `fun`, undeclared types and implicit dynamic fallback. Numeric,
bool, enum, vector and struct values are never null and are initialized by default.
Strings, collections, function values
and host objects may be null and default to null. Using a null reference is a
runtime error.

There are no pointers or `T&` declarations, parameters, or returns. Structs and
vectors copy by value, including nested struct fields; functions return modified
values for the caller to assign. Vectors have float32 components and checked
component writes; Quaternion uses `w, x, y, z` order. Built-in imports expose
checked math, string/regex, collection, time, JSON and HTTP APIs; script modules,
typed foreach and signature-bound coroutines are supported. See the
[struct](Samples/neocore/scripts/structs.nc), [vector](Samples/neocore/scripts/vectors.nc)
and [particles](Samples/neocore/scripts/particles.nc) samples and the [JSON guide](docs/JSON.md).

Typed host schemas declare native classes with optional single inheritance,
structs, globals, methods, events and properties before compilation. A host
global such as `this` keeps its declared type. Use `as` to access derived
members. Calls go to a fixed binding without a per-member name
lookup, and hosts resolve object IDs when a member call begins. See the
[binding contract and current limits](docs/HostBindings.md).

```cpp
int Fib(int n)
{
    if (n < 2)
        return n;
    return Fib(n - 1) + Fib(n - 2);
}

int result = Fib(12);
print(result);
```

`int` is a signed 64-bit integer and `float` is a 64-bit floating-point value.
Each enum is a distinct type with a signed 64-bit code. See the
[script guide](docs/ScriptAuthoring.md#enums) for module access and the
[API reference](docs/API.md#language-intrinsics) for conversion syntax and migration.
**`int32` and `float32` are not scalar types that scripts can declare;** 32-bit
storage exists only in `array32<int>` / `array32<float>` and vector components.
Compact-array reads produce ordinary int64 / float64 values; writes check the int32
range or round to float32.

Checked expressions lower through a typed intermediate representation that keeps
resolved types and source locations. Numeric operations, scalar writes, script calls
and returns become dedicated typed instructions, values live in eight-byte untagged
slots whose storage the compiler decides, and the loader further specializes
instructions at load time. Declarations, control flow, calls with special lowering
and some aggregate operations use separate ordered lowering paths. See the
[language design](docs/StaticTyping.md) and [typed storage](docs/TypedStorage.md).

NeoCore requires program image container version 7 and backend bytecode `0189`.
Recompile cached images and bundled assets from source, including version 7
containers with `0188` bytecode. The loader also rejects dynamic NeoScript images.
Rebuild C++ hosts against matching headers. NeoScript C#/C hosts must migrate
to the separate NeoCore C ABI.

## Build and run

Requirements: **CMake 3.21+, a C++11-compatible compiler, and a C99 compiler** for
the bundled PCRE2 source. MSVC's default C++14 mode does not raise the source
requirement. Non-Windows checks use strict C++11.

When Node.js is available, CTest also runs the [VS Code extension tests](Tools/vscode-neocore/README.md#regression-checks).
Run `npm ci --ignore-scripts --prefix Tools/vscode-neocore` before the first
test run to install the JSONC parser and grammar test dependencies.

```sh
cmake -S . -B Build/neocore -DNEOCORE_BUILD_TESTS=ON -DNEOCORE_BUILD_EXAMPLES=ON
cmake --build Build/neocore --config Release --parallel
ctest --test-dir Build/neocore -C Release --output-on-failure
```

See [Runtime validation](docs/RuntimeValidation.md) for long runs, scene teardown and generated gameplay checks.

| CMake option | Effect |
| --- | --- |
| `NEOCORE_BUILD_TESTS` | Typed regressions |
| `NEOCORE_BUILD_EXAMPLES` | Console and the typed game-host example |
| `NEOCORE_BUILD_UNITY_BRIDGE` | C ABI plugin and its checks |
| `NEOCORE_ENABLE_C1` | Build the [C1 whole-function JIT](docs/Jit.md) by default on Windows x64, Linux x86-64 and Android arm64-v8a. Enable it with `--jit on` or `RuntimeOptions::enableJit` to compile all functions at load time, including unused ones. |
| `NEOCORE_BUILD_JIT_TESTS` | Build the SLJIT smoke test and, with C1, the VM differential test. MSVC x64 also checks [host exception handling across JIT frames](docs/Jit.md#windows-x64-exception-handling). Off by default. |
| `NEOCORE_CONSOLE_HTTP` | libcurl HTTPS transport for the console |
| `NEOCORE_ENABLE_IPO` | Whole-program optimization; off by default because it relinks every test slowly. Compare timings only between builds with the same setting |
| `NEOCORE_STATIC_CRT` | Static MSVC runtime; on when NeoCore is the top-level project, and an explicit `CMAKE_MSVC_RUNTIME_LIBRARY` is kept |

C++ hosts link `NeoCore::Runtime`. For a multi-configuration CMake build:

```powershell
Build/neocore/bin/Release/neocore.exe --check Samples/neocore/scripts/fibonacci.nc
Build/neocore/bin/Release/neocore.exe --file Samples/neocore/scripts/fibonacci.nc
```

For Visual Studio, open **[NeoCore.sln](NeoCore.sln)** at the repository root and
select `Console` as the startup project; **[Windows/NeoCore.sln](Windows/NeoCore.sln)**
opens the library alone. F5, or `neocore` without arguments, opens the interactive
sample menu: select a sample by number or name, enter `smoke` to run all offline
functional samples, or `q` to quit. `neocore --sample-dir "path/to/scripts" --run hello`
chooses the sample directory explicitly. From a developer prompt:

```bat
MSBuild NeoCore.sln /p:Configuration=Release /p:Platform=x64 /m
Build\Windows\bin\x64\Release\neocore.exe --file Samples\neocore\scripts\fibonacci.nc
```

[`Windows/NeoCore.vcxproj`](Windows/NeoCore.vcxproj) builds the frontend and backend
into one static library. Include `NeoCore.h` in the host. The console is
`Build/Windows/bin/<platform>/<configuration>/neocore.exe` (`Win32` for x86).

| Configuration | Library under `Build/Windows/lib` | CRT |
| --- | --- | --- |
| Release x64 | `NeoCore64.lib` | `/MT` |
| Debug x64 | `NeoCore64-d.lib` | `/MTd` |
| Release x86 | `NeoCore32.lib` | `/MT` |
| Debug x86 | `NeoCore32-d.lib` | `/MTd` |

`--check <file>` compiles without running. `--file <file>` runs a checked
program until it finishes or fails, with no limit on resumes after `sleep`.
Sample runs allow up to 30,000 resumes per sample. `--emit-backend <file>`
prints the lowered statement skeleton for diagnostics.
If writing or flushing standard output fails, a successful console command
[reports the error and exits with code 1](docs/SampleMigration.md).
Execution omits debug metadata unless `--debug` comes first, for example
`neocore --debug --file source.nc`; run timed benchmarks without it. The
[console feature matrix](docs/SampleMigration.md) lists smoke tests and remaining
tooling limits. The [mini game host](Samples/neocore/minigame/README.md) runs one
`.nc` program in three instances. It demonstrates inherited members,
`is` and `as`, callback reentry, suspension and stale IDs. Its second mode
records 120 frames for offline replay. Both hosts collect once per shared
runtime after updating all instances.

[`Samples/bench/check.nc`](Samples/bench/check.nc) checks all eight benchmark
algorithms on small inputs without timers; [`Samples/bench/bench.nc`](Samples/bench/bench.nc)
holds the timed workloads. Earlier measurement snapshots stay under `docs/`
(`FirstNcBenchmark`, `TypedVmBenchmark`, `TypedIrBenchmark`, `ThreeWayBenchmark` 1–3);
each describes only the build it measured.

### Performance test results

Sources: [`Samples/bench/bench.nc`](Samples/bench/bench.nc) (NeoCore) ·
[`bench.lua`](Samples/bench/bench.lua) · [`bench.cpp`](Samples/bench/bench.cpp) — the
three files implement the **same eight algorithms**, statement for statement, and
every run checks the same eight checksums.

```text
CPU       : Intel Core i7-12700F (12C/20T)      RAM : 64 GB
OS        : Windows 11 Pro 64-bit (build 26300)
NeoCore   : CMake Release, MSVC 19.51 /O2 /Ob2 /MT, static CRT, no IPO (`neocore.exe`)
JIT       : the same `neocore.exe` with `--jit on`
Lua       : Lua 5.5.0 (official Win64 binary)
C++       : MSVC 19.51 /O2 /std:c++17 (x64)
```

Lower is better. **ms** is the median of five rotated serial rounds after a warmup;
each process reports the best of five in-process repetitions. The `vs NeoCore`
columns give NeoCore's time divided by that language's time, so `0.49x` means the
language needed about twice NeoCore's time. **NeoCore** is the bytecode interpreter,
the default. [NeoCore JIT](docs/Jit.md) compiles the script while loading it, and that
time is not part of the results. Per-round ranges, executable hashes and
the dispatch-loop position are in [docs/FourWayBenchmark.md](docs/FourWayBenchmark.md);
the procedure and its rules are in [docs/Benchmarking.md](docs/Benchmarking.md).

| Benchmark | What it stresses | NeoCore (ms) | NeoCore JIT (ms) | Lua (ms) | C++ (ms) | JIT vs NeoCore | Lua vs NeoCore | C++ vs NeoCore |
| :-------- | :--------------- | -----------: | ---------------: | -------: | -------: | -------------: | -------------: | -------------: |
| `loop_sum` | integer loop, VM dispatch floor | **133** | 23 | 198 | 13.0 | 5.88x | 0.67x | 10.23x |
| `float_math` | float mul/add/sub chain | **152** | 85 | 317 | 59.4 | 1.80x | 0.48x | 2.56x |
| `func_call` | script function call overhead | **77** | 15 | 159 | 4.4 | 5.19x | 0.49x | 17.62x |
| `fib_recursive` | recursion, fib(32) | **76** | 39 | 92 | 7.0 | 1.95x | 0.83x | 10.86x |
| `array_rw` | sequential list write + read | **29** | 10 | 48 | 2.5 | 2.81x | 0.60x | 11.56x |
| `map_str` | string-key hash lookup | **34** | 16 | 42 | 61.9 | 2.13x | 0.80x | 0.54x |
| `string_ops` | string build + length | **34** | 26 | 146 | 13.9 | 1.29x | 0.23x | 2.44x |
| `particles` | game-style float + list sim | **42** | 7 | 50 | 3.6 | 5.71x | 0.84x | 11.76x |
| **total** | | **577** | 221 | 1052 | 165.7 | 2.61x | 0.55x | 3.48x |

- NeoCore is faster than Lua in all eight cases, with separated per-round ranges.
  The sum of case medians is 45% below Lua, and 79% below Lua with the JIT.
- The JIT is faster than the interpreter in all eight cases, with separated ranges.
  Its sum is 62% below the interpreter.
- `map_str` is the one case where C++ is slower: its reference uses
  `std::unordered_map<std::string, int>` and hashes on every lookup, while the
  scripts hash interned keys once.
- Code placement moves single cases between otherwise identical builds by up to
  about 25%, so differences are evidence of a change only when the per-round ranges
  separate. Numbers from other sessions or machines are not comparable.

## Embedding

`NeoSource/NeoCore.h` is the static entry point in namespace `NeoCore`. A `Runtime`
owns the shared backend VM and fixed host bindings; `Compile`/`LoadImage` create
programs, and each program's `CreateInstance` creates independent execution state
that shares compiled code. `Run` executes top-level code once; `Call` checks an
exported function's declared signature before invoking it. Host values include
scalars, null references, vectors, typed native IDs, collections, structs and
function values; structs and vectors copy by value, and collections keep shared
identity. Retained closures are bound to their creating instance and become invalid
after its reset or destruction. Host callbacks receive the caller instance separately
from the receiver object, and delayed events keep an instance ID that they resolve
through `Runtime::FindInstance` before calling back. Runtime-owned values stay
program-local even when programs share a VM. Supply `HostBindings` from `NeoSource/NeoCoreHost.h` to expose
statically checked methods and properties; saved images rebind the host schema
without recompiling and must come from a trusted matching compiler. Embedded editors
use `Runtime::GetDebugger()` for breakpoints, stepping, call stacks and typed
variable snapshots. Details: [Embedding](docs/Embedding.md),
[host bindings](docs/HostBindings.md).

## Documentation and tools

| Document or tool | Status |
| --- | --- |
| [Architecture](docs/Architecture.md) | Pipeline from source to execution, VM and API class relationship diagrams, source map; [Architecture.html](docs/Architecture.html) is the same content with page styling for local viewing |
| [Editor analysis](docs/EditorAnalysis.md) | Completion, hover, signatures, document reuse and invalidation |
| [Static language](docs/StaticTyping.md) | NeoCore rules and supported scope |
| [Typed host bindings](docs/HostBindings.md) | C++ schema, object IDs, property calls, and lifetime/reentry contract |
| `NeoSource/NeoCore.h`, `neocore` | Static frontend entry points |
| [Script authoring](docs/ScriptAuthoring.md), [API](docs/API.md) | `.nc` syntax, checked library surface, and examples |
| [VM collection](docs/GarbageCollection.md) | Scheduling, ownership, deferred destruction, per-VM counters and measurements |
| [Embedding](docs/Embedding.md), [Unity](docs/Unity.md) | C++ hosting, typed C ABI, and Unity integration |
| [Unity overview](Unity/README.md), [bridge guide](Unity/NeoCore/README.md) | Managed values, schemas/callbacks, images, module and HTTP adapters |
| [Visual Studio grammar installer](Tools/visual-studio/install-grammar.ps1) | Run `pwsh -File Tools/visual-studio/install-grammar.ps1` from the repository root, then reopen any `.nc` tabs for syntax highlighting. |
| [VS Code extension](Tools/vscode-neocore/README.md) | `.nc` highlighting, completion, diagnostics, and DAP debugging |

The inherited [NeoScript engine demo](https://www.youtube.com/watch?v=Wi3EgWx38Vs)
shows the original engine integration.

## Author and contact

- **Author:** JRoot
- **Email:** [hangulcode@gmail.com](mailto:hangulcode@gmail.com)

## License and provenance

NeoCore is derived from NeoScript and distributed under the [MIT license](LICENSE).
The original Copyright (c) 2018-2026 NeoScript contributors attribution is retained.

JSON and decimal input use **[yyjson 0.13.0](https://github.com/ibireme/yyjson)**,
Copyright (c) 2020 YaoYuan, under the **[MIT license](ThirdParty/yyjson/LICENSE)**.
The [bundled copy](ThirdParty/yyjson/README.md) includes two fixes for rounding long numbers.
Include [`THIRD_PARTY_NOTICES.txt`](THIRD_PARTY_NOTICES.txt) with redistributed builds
that use the compiler or runtime. See [JSON API and build notes](docs/JSON.md).

Redistributed copies must retain the applicable copyright and license notices.

The core has no HTTP/TLS library dependency. C++ hosts provide `IHttpTransport`
through `CompileOptions::httpTransport`; Unity hosts supply the managed transport
adapter. The `.nc` console connects [libcurl](https://curl.se/libcurl/) for
HTTP/HTTPS: its native Windows build downloads pinned libcurl 8.23.0 (SHA-256
verified), links it statically, and uses Schannel with the Windows certificate store.
Core-only builds do not fetch curl. See
[transport integration](docs/Embedding.md#modules-http-and-serialized-programs), and include
`THIRD_PARTY_NOTICES.txt` when distributing the console. The inherited backend uses
bundled [PCRE2](ThirdParty/pcre2) for regular expressions; retain its license notices
when distributing it.
