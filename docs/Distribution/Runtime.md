# Running and diagnosing scripts

```powershell
.\Tools\neocore.exe --file .\Docs\NeoCore\Examples\lookup.nc
.\Tools\neocore.exe --jit on --stats --file .\Docs\NeoCore\Examples\lookup.nc
.\Tools\neocore.exe --debug --jit off --file .\Docs\NeoCore\Examples\lookup.nc
```

- The standalone console and a VM created with default runtime options start with JIT **off**. An embedding application can set a different default or disallow JIT. Check the application settings first.
- Use `--check` for type checking and backend compilation without execution. Use `--file` to execute a standalone program. `--debug` enables source locations for runtime diagnostics. Use `--jit off` when debugging.
- On a supported Windows x64 build, `--jit on` requests native code. With `--stats`, `prepare_ms` measures initial whole-program JIT preparation on success. Preparing the same program again does not pay that cost per instance. A zero value alone cannot tell you the effective mode.
- In a native host, set `RuntimeOptions::enableJit` before `Runtime::Create`. Inspect `Runtime::IsJitEnabled()` after creation. Check the result of `Prepare` before creating instances. `Program::GetJitStats().prepareNanoseconds` belongs to the program. Divide by 1,000,000 for milliseconds. Do not sum that value once per instance.
- Host API calls need the correct schema and native implementations. A schema is enough for type checking. Use the host application for integration tests. The compiler reports invalid argument counts, input types and writes to read-only members. Check the exit code before using generated results.

## Native object types

A C++ host that registers an object type must supply a resolver even when
scripts only pass IDs. This example uses one live actor and no host members
or globals. Keep the actor alive for the lifetime of the runtime.

```cpp
NeoCore::HostSchema schema;
struct Actor { NeoCore::TypeId type; std::uint64_t id; };
Actor actor = {schema.AddObject("Actor"), 7};
NeoCore::HostBindings bindings(schema,
    [](void* data, NeoCore::TypeId type, NeoCore::ObjectHandle id) -> void* {
        auto* a = static_cast<Actor*>(data);
        return type == a->type && id.value == a->id ? a : nullptr;
    }, &actor);
NeoCore::Error error;
auto runtime = NeoCore::Runtime::Create(bindings, error);
```

In a game, look up each live ID and check its type before returning a
borrowed pointer. Return `nullptr` for stale or incompatible IDs. Without a
resolver, runtime creation fails with `host bindings require an object resolver`.
The standalone compilation and image helpers perform the same check.
Use `NcOptionsSetResolver` in C or `CompileOptions.SetResolver` in Unity.

## Loading compiled images

`Program::LoadImage` requires container version 7 with bytecode `0189`.
Recompile older images from the original `.nc` source with `Program::CompileImage`.
This also applies to version 7 containers holding `0188` bytecode.

A C++ module loader can add imports to the same file list that supplied the
entry script. For example, if the list grows while compiling `main.nc`, both
regular and debug images keep `main.nc` as the entry file. If an older build
produced an image that fails to load with `invalid NeoCore image entry file`,
recompile it from source with the updated runtime.

## Vector buffers in C++ hosts

`Scalar::ReadArray(buffer, count, offset)` and `Scalar::WriteArray(buffer, count, offset)`
copy whole elements. The offset defaults to zero. Use `Vector2ArrayElement` for
`array<Vector2>` (xy) and `Vector4ArrayElement` for `array<Vector4>` (xyzw).
Both methods return `void`. A type mismatch throws `std::invalid_argument`
before copying. This includes a Vector4 buffer used with `array<Quaternion>`
in both the interpreter and JIT.

Use `rotations.At(i)` to read a quaternion. To set an existing element, pass
four floats in wxyz order.

```cpp
const float identity[] = {1, 0, 0, 0};
rotations.Set(0, NeoCore::Scalar::Vector(NeoCore::Scalar::Kind::Quaternion, identity));
```
