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
