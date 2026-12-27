# NeoCore Architecture

How a `.nc` source becomes a checked image and runs inside the untagged eight-byte
VM, which classes own what, and where the host, tooling and tests attach. This
overview was first written against the `dev` branch on 2026-11-08. The styled
[HTML version](Architecture.html) shares the figures below. The design documents this page summarizes are
[StaticTyping.md](StaticTyping.md), [TypedStorage.md](TypedStorage.md),
[HostBindings.md](HostBindings.md), [Embedding.md](Embedding.md) and
[RuntimeContracts.md](RuntimeContracts.md).

| Fact | Value |
| --- | --- |
| VM slot (`VarInfo`) | 8 bytes, untagged |
| Instruction (`SVMOperation`) | 8 bytes, one-byte opcode |
| Boundary view (`ValueRef`) | two pointers |
| Image version (`NEO_VER`) | `0186` |

Contents: [Pipeline](#1-pipeline) · [Typed front end](#2-typed-front-end) ·
[Lowering and export](#3-lowering-storage-inference-and-export) ·
[Image and loader](#4-image-format-and-loader) · [Virtual machine](#5-virtual-machine) ·
[Values and storage](#6-values-and-storage) · [API and host boundary](#7-public-api-and-host-boundary) ·
[Tooling and tests](#8-tooling-samples-and-tests) · [Class diagrams](#9-class-relationship-diagrams) ·
[Source map](#10-source-map)

## 1. Pipeline

Five stages hand plain data structures to each other. No stage keeps pointers into
another stage's state after the hand-off, which is what lets the console compile
without running, the loader validate images produced earlier, and hosts load an
image without the front end.

![Compilation and execution pipeline](architecture/pipeline.svg)

*Figure 1. Source to execution. The image in the middle is the only persistent
artifact; everything to its right is rebuilt from it at load time.*

Three decisions shape the rest of this page.

- **Checked before lowered.** The typed front end rejects a program before any
  instruction exists, so lowering never infers a type; it reads the typed IR and the
  signatures the front end recorded.
- **The compiler owns storage.** Frame layouts, call windows and copy and release
  policies are decided at compile time and serialized. The loader validates them.
  The VM never writes a type tag into a frame slot.
- **Untagged payloads.** A VM slot is eight bytes. The loader selects operations using declarations. It keeps a sparse list of owning offsets for cleanup. Host values carry their own tags.

## 2. Typed front end

`NeoCoreCompiler.cpp` holds the complete static language: a tokenizer, a
recursive-descent parser that builds statement and expression trees, and a checker
that resolves names, types and conversions. Its output is `StaticCompileResult`: the
`TypedIR`, function and global signatures, debug symbols and the diagnostics list.
Compile-time definitions and the optional host schema are inputs. `NeoCoreModules.cpp`
checks UTF-8 in each original file with `NeoUtf8.h` before merging sources into
a `ModuleBundle`. The compiler reuses that check and a source map for diagnostics.

| Class | Role |
| --- | --- |
| `TypeRegistry`, `TypeDesc` | Interned type identities: scalars, strings, vectors and quaternions, lists, maps, sets, typed arrays, structs with `StructField` lists, function types, host object types and builtin objects. A `TypeId` is an index; the kind decides storage later. |
| `TypedIR`, `IRFunction`, `IRNode` | The checked expression graph. Each function records parameter and return types; each node records its value type and operands, so lowering emits fixed numeric instructions, selectors and typed element access without inference. |
| `HostSchema`, `HostBinding`, `HostProperty`, `HostGlobal` | Host functions, properties and globals with exact signatures and binding ids. The checker treats them as part of the language; the loader and runtime validate calls against the same ids. Schemas serialize for the Unity package. |
| `NeoCoreApi.h/.cpp`, `NeoCoreApiTable.inc` | The built-in API registry: one declaration line per API (owner, signature in language syntax, flags, body). The checker, storage inference, tooling and the runtime body table are all generated from it; `ApiDeclaration` shares its signature model (`ApiParameterMode`, parameter names) with `HostBinding`. |
| `NeoCoreDiagnostics.h`, `NeoCompileLimits.h` | Diagnostic records with source spans, and the fixed compile limits (argument counts, slot counts, literal sizes) that both the front end and lowering enforce. |

## 3. Lowering, storage inference and export

Lowering reuses the NeoScript parser machinery (`NeoParser.cpp`, `NeoTextLoader.h`)
as an instruction emitter. The source is re-read through `CArchiveRdWC`, but typed
constructs are emitted from the `TypedIR` attached to the archive: numeric
expressions, scalar writes, calls and returns come from the IR with exact
signatures, ordered arguments and explicit value copies. Per-function state lives in
`SFunctionInfo` (code buffer, locals, temporaries, captures, call plans) under
`SFunctions`; globals live in `SVars`.

The first runtime initializes a read-only `TokenTables` object inside
`NeoVMSystem::Initialize`. It holds token descriptions, the keyword lookup,
the keyword initials and the maximum keyword length. The existing
`std::call_once` publishes the completed tables to all runtimes, even when
a host creates its first runtime before `main()`. The parser checks the
pointer once on entry and reuses it for every token.

The shared token, keyword, built-in API and type tables use process-lifetime
storage. Their initialization runs once on first use and registers no exit
callbacks. This keeps the tables available to global host destructors and
avoids registering a destructor while a worker is being stopped. Only fixed
shared data and a weak executor registry use this storage. Instances own
their execution state and retain the default executor until their pools close.

- **Call plans.** Each call site records a `CompileCallStorage` plan with its
  argument sources, result slot and the code position at which the plan becomes
  active. A direct call whose window holds only payload values emits no
  `PREPARE_CALL`, and the last computed argument writes straight into the window slot.
- **Getter folding.** A function whose whole body returns one global is remembered
  when it is finalized; later argument-less calls to it become a copy of that global.
- **Storage inference.** `NeoStorageCompiler.inl` walks the emitted instructions and
  the call plans until no slot kind changes, binding every local, temporary, global
  and window slot to a `SlotKind`. A conflict is a compile error that names the slot
  and both kinds.
- **Operand expansion.** `NeoExtendedOperands.inl` inserts `LOADK`, `LOADG`
  and `STOREG` for values outside the shared direct range. The compiler
  tracks instruction indices through optimization and expansion. It adjusts
  jumps and debug locations before encoding 16-bit operands.
- **Export.** `NeoExport.cpp` permutes each frame so owned slots form one block after
  the arguments, stamps the copy or release policy on every `MOV`, `LOADK` and
  `VAR_CLEAR`, renumbers operands to frame slots and writes the image chunks.
  After whole-program storage inference, the compiler expands
  and encodes one function at a time. It releases each instruction buffer
  after emission. The parent and child supply their respective capture
  slots as each frame is laid out.

![Instruction encoding](architecture/instruction.svg)

*Figure 2. The opcode byte selects the primary handler. The low four bits of
`argFlag` carry the storage policy for a copy or the variant for `NOP_RT_PAIR`
and `NOP_RT_TO_FOR`.*

## 4. Image format and loader

The loader requires container version 7 and backend bytecode `0186`
(`NEO_VER` in `NeoConfig.h`). Recompile all earlier images from source.
An optional `FUNT_INIT` function prepares variables on creation and reset.
Function 0 runs the remaining top-level code on `Run` or the first `Call`.
`CompileImage` creates the container from source. An executable program
retains no serialized copy. A 32-bit unsigned length covers the entire
image. The loader converts function byte positions to instruction indices.
It sorts function IDs by entry point and checks each function within its own
instruction range. The debugger and error traces use binary search on
that same index.
The VM saves a 32-bit byte offset from the start of the code.
Eight-byte instructions leave the low three bits free for two flags
and one reserved bit. Ordinary images save the source file list. Debug images include symbols and
line mappings. The loader restores the storage of exported globals from the
declared type and bytecode slot layout in both modes.
The separate [host schema JSON format](HeadlessHost.md) uses version 5 for
native inheritance. Recompile older images that contain a `target` declaration
after migrating the source to explicit casts.
`CNeoVMProgram::Create` runs three passes:

1. **Load** reads the chunks into `SFunctionTable` records, `CallStoragePlan`s,
   switch tables, range descriptors, constants and the collection layouts. The loader validates global and local declarations before dropping private slot types in release programs.
2. **VerifyCode** checks every instruction: operand ranges against the frame, policy
   bytes against declared kinds, jump targets, plan indices and call signatures.
3. **PatchLocalOps** rewrites the code for execution: local conversions,
   calls and returns, one-byte runtime opcodes for the numeric families,
   integer immediate forms, local copy and immediate-store forms, typed range
   branches, in-place loop-entry tests and paired adjacent instructions (the
   second instruction stays in place for incoming branches). These opcodes never
   appear in a stored image; the disassembler maps them back.

For direct scalar field access in a list of structs, the `ROWS` chunk describes
field storage kinds. The loader verifies the instructions against those layouts.
When loading a saved program, NeoCore also checks the layouts against the outer
image's type table.

A loaded program is immutable and reference counted. Several VMs, instances and
threads share one program.

## 5. Virtual machine

`CNeoVM` is the engine instance. It owns the allocation pools for strings,
lists, maps, sets, typed arrays, closures, coroutines and async requests, the
execution-context pool, the loaded programs and the cycle collector. `CNeoVMWorker`
is one execution engine over a VM: it holds the current program, the globals of an
instance, the active context and the registers of the running frame. Each
activation runs inside a `CoroutineInfo` context from `NeoExecContextPool`; the main
context and user coroutines share one representation, so `sleep`, `yield`, time
slices and breakpoints only park a context.

### Dispatch loop

The worker selects a `RunInternal<MODE>` loop on entry. `Debug` handles
breakpoints and stepping. With debugging off, a time limit, profiling or a job
stop check selects `Controlled`. Other calls use `Fast`. The loop handles frequent
instructions inline and sends less frequent ones to `ExecuteColdOp`. Handlers
live in `NeoVMWorker_Handlers.inl` (generic), `NeoVMWorker_Typed.inl` (numeric,
vector, array and container operations) and `NeoVMWorker_Move.inl` (copies and
script calls).

### Frames and calls

![Frame layout](architecture/frame.svg)

*Figure 3. Frame layout decided by the exporter. The callee's frame starts at the
caller's window, so arguments are never copied twice.*

Script calls push an `SCallStack` record with the return address, frame base and the
caller's function index; natives run through `CallNative` with the plan that
describes their window. Errors and cancellation enumerate the saved frames
(`ForEachContextFrameSlot`) through the program's layouts to release owned values
exactly once and then zero the used stack range. If the callee has returned
but the caller has yet to claim its result or `out` arguments, the saved next
instruction identifies the pending ownership plan. See [frame cleanup](TypedStorage.md#compiler-and-call-layouts).

### Builtins, libraries and memory

`NeoLib.cpp` implements the built-in API bodies; its body table is generated from `NeoCoreApiTable.inc` and indexed by the loader-bound API number.
`NeoJson.cpp`, `NeoTime.cpp`, `NeoRegex.cpp` (vendored PCRE2) and `NeoHttp.h`
(through a host-supplied `IHttpTransport`) back the library modules. Heap objects
are reference counted. Containers that can form cycles are tracked.
The shared runtime performs one adaptive collection after all instances
update. `CollectGarbage` and `CollectGarbageForFrame` both advance graph
inspection and destruction, then trim empty pool pages. The latter reports
release work and accepts an optional time hint in microseconds. See [VM collection](GarbageCollection.md)
for ownership during suspension, work budgets and forced cleanup.

## 6. Values and storage

| Representation | Where it lives | Type information |
| --- | --- | --- |
| `VarInfo` (8 bytes) | Frame slots, globals, constants, closure captures, typed vector arrays, list elements, record fields, map keys and values, set elements | The instruction, call signature or fixed collection layout. |
| `BoundaryValue` (two slots plus a one-byte tag) | Host transfers, native scratch values and GC work lists | Its own tag. |
| `ValueRef` (payload pointer plus type-byte pointer) | A borrowed view created only at boundaries: collections, natives, conversions, the debugger | The view refers to a shared storage identifier or to the tag of an external value. |
| Heap objects | `StringInfo`, `ListInfo`, `MapInfo`, `SetInfo`, `ArrayInfo`, `ClosureInfo`, `CoroutineInfo`, `AsyncInfo`, pooled by `CNeoVM` | Reference counted; copy and release follow the storage policy carried in the instruction or layout. |

Nullability follows the type: numbers, vectors, quaternions and structs never hold
null; strings, collections, function values, coroutines and host objects use a zero
payload for null. Structs use fixed records with a shared field layout and are copied on assignment.
Vector2 uses one eight-byte slot. Vector3, Vector4 and Quaternion each use two adjacent slots, including in typed collections. The loader translates logical slot numbers into physical offsets.

## 7. Public API and host boundary

`NeoSource/NeoCore.h` (namespace `NeoCore`) is the embedding API. A `Runtime` owns
the backend engine, a `HostRuntime` that resolves host bindings, and an optional
`Debugger`. `Runtime::Compile` runs the front end and lowering and returns a
`Program`, which keeps the checked result, the module bundle, the image bytes and
the backend program handle. `Program::CreateInstance` produces an `Instance` with
its own globals, a `HostInstance` for per-instance host objects and the handle used
to call script functions with `Scalar` arguments and `Result` values. Hosts never see
`VarInfo`; values cross the boundary as `BoundaryValue` conversions in
`NeoCoreValueBoundary` and `NeoCoreHostBridge`.

- **Bindings.** `HostBindings` pairs a `HostSchema` with a resolver and functions
  keyed by binding ID. Native subclasses inherit their parent's bindings.
  The resolver checks live IDs against the requested type. Borrowed pointers
  cannot survive reentry or external deletion. The rules are in
  [HostBindings.md](HostBindings.md).
- **Backend shim.** `NeoScript.h` and `NeoScriptShim.cpp` are internal. Hosts use
  `NeoCore.h`. The backend accepts lowered source with checked typed IR after
  the frontend resolves script imports and lowers host properties to getter and
  setter calls. The shim manages program and instance handles and native bindings.
- **Debugger.** `Debugger` attaches to an instance, implements `INeoVMDebugListener`
  and exposes breakpoints, stepping, stack frames and variables. The DAP server in
  the console sits on top of it.
- **C ABI and Unity.** `Unity/NeoCore/NeoCoreC.h` is the C header over the same API;
  `Unity/com.neocore.unity` is the C# package with managed value wrappers, schema
  import and callbacks.

## 8. Tooling, samples and tests

| Component | Location | Notes |
| --- | --- | --- |
| Console runner | `Samples/neocore` | `neocore --file`, `--check`, `--asm`, `--debug`; sample and regression modes (`--smoke`, `--bench-check`, `--compiler-error-regression`, `--pooltrim-check`); the stdio `--dap` and `--lsp` servers. `ConsoleHost.cpp` provides the host schema the samples use. |
| Benchmarks | `Samples/bench` | `bench.nc` (timed) and `check.nc` (checksums only) with the Lua and C++ references. Results and method: [FourWayBenchmark.md](FourWayBenchmark.md). |
| Mini game | `Samples/neocore/minigame` | [C++ host](../Samples/neocore/minigame/README.md) demonstrating native inheritance, per-instance events, frame collection and motion replay. |
| VS Code extension | `Tools/vscode-neocore` | Highlighting, completion and diagnostics through the LSP mode; debugging through the DAP mode. |
| Tests | `Tests` | C++ regressions under CTest (storage, typed ops, collections, hosts, images, modules, debugger) and Python protocol and CLI regressions. Linux builds and the Android NDK syntax check guard the non-Windows paths. |

## 9. Class relationship diagrams

Teal arrows mean ownership (the source creates and destroys the target); grey arrows
mean a non-owning reference or a call relationship.

### Public API

![Public API class relationships](architecture/api-classes.svg)

*Figure 4. Lifetimes compose through shared pointers: a Program keeps its Runtime
state alive and an Instance keeps its Program alive, so a host never has to order
destruction.*

### Virtual machine core

![VM core class relationships](architecture/vm-classes.svg)

*Figure 5. A worker runs one context at a time. Every frame it executes is described
by the program's immutable layout, which is why cleanup after an error can walk
saved frames without any per-frame runtime table.*

### Compiler

![Compiler class relationships](architecture/compiler-classes.svg)

*Figure 6. Compiler stages exchange plain data; no stage keeps pointers into another
stage's state after the hand-off. The same `NeoVMTypedOps.h` macros describe each
typed opcode once for lowering, validation, disassembly and execution.*

## 10. Source map

| Area | Files | Responsibility |
| --- | --- | --- |
| Public API | `NeoCore.h/.cpp`, `NeoCoreHost*.h/.cpp`, `NeoCoreInstanceContext.h`, `NeoCoreValueBoundary.h/.inl`, `NeoCoreValues.inl`, `NeoCoreDebugger.h/.inl`, `NeoCoreDebugAccess.h`, `NeoCoreConsoleAccess.h`, `NeoCoreOptions.h` | Runtime, Program, Instance, host bindings and schema, value conversion at the boundary, debugger, console and debug access points. |
| Front end | `NeoCoreCompiler.h/.cpp`, `NeoCoreTypes.h/.cpp`, `NeoCoreIR.h`, `NeoCoreApi.h/.cpp`, `NeoCoreApiTable.inc`, `NeoCoreDiagnostics.h`, `NeoCompileLimits.h`, `NeoCoreModules.h/.cpp`, `NeoCoreImage.h/.cpp`, `NeoCoreTextFile.h`, `NeoCoreScriptHost.h` | Static language, type registry, typed IR, builtin surface, limits, module bundling, image container. |
| Decimal conversion | `NeoNumberFormat.h/.cpp`, `NeoJsonVendor.cpp` | Shared binary64 input for the compiler, text loader, VM and JSON reader. The formatter also supplies display and round-trip text. |
| Lowering and export | `NeoParser.h/.cpp`, `NeoTextLoader.h/.cpp`, `NeoExport.h/.cpp`, `NeoStorageCompiler.inl`, `NeoExtendedOperands.inl`, `NeoArchive.h` | Instruction emission from the typed IR, storage inference, frame layout, image writing. |
| Program and VM | `NeoVM.h/.cpp`, `NeoVMInternal.h`, `NeoVMProgram.h/.cpp`, `NeoVMWorker.h/.cpp/.inl`, `NeoVMWorker_Handlers.inl`, `NeoVMWorker_Typed.inl`, `NeoVMWorker_Move.inl`, `NeoVMWorker_Var.inl`, `NeoVMTypedOps.h`, `NeoVMError.h`, `NeoConfig.h`, `NeoNumeric.h` | Loader and validation, dispatch loop and handlers, calls and frames, errors, opcode tables, image version. |
| Heap objects | `NeoVMList.h/.cpp`, `NeoVMMap.h/.cpp`, `NeoVMSet.h/.cpp`, `NeoVMArray.h`, `NeoVMVector.h`, `NeoVMHash.h`, `NeoVMMemoryPool.h`, `NeoQueue.h`, `UTFString.h`, `NeoUtf8.h`, `NeoStringLimits.h` | Collections, typed arrays, vector storage, hashing, pools and string utilities. |
| Libraries | `NeoLib.cpp`, `NeoJson.h/.cpp`, `NeoTime.h/.cpp`, `NeoHttp.h`, `NeoRegex.h/.cpp` | Builtin natives, JSON, time, HTTP transport interface, regular expressions. |
| Backend shim | `NeoScript.h`, `NeoScriptShim.cpp` | The `IRuntime` interface and its implementation over the engine with handle tables. |
| Hosts and tools | `Samples/neocore`, `Samples/neocore/minigame`, `Samples/bench`, `Unity/NeoCore`, `Unity/com.neocore.unity`, `Tools/vscode-neocore`, `Tests` | Console and servers, sample host, benchmarks, C ABI and Unity package, editor extension, regressions. |

The typed VM migration is ongoing. [StaticTyping.md](StaticTyping.md) lists the
implemented subset and remaining milestones, and [TypedStorage.md](TypedStorage.md)
records the current storage rules; keep this page in step with both when the
pipeline or ownership changes.
