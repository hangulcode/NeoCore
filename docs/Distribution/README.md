# NeoCore scripting

Start with [language basics](Language.md), [running scripts](Runtime.md) and the [built-in reference](../API/NeoCore.md).
SDK packaging generates the language guide and built-in reference. Those two links work in the installed SDK. In the source repository, see `docs/ScriptAuthoring.md` and `docs/API.md`.

Examples are UTF-8 `.nc` files. Run the commands from the installed tools directory.

```powershell
.\Tools\neocore.exe --check .\Docs\NeoCore\Examples\lookup.nc
.\Tools\neocore.exe --file .\Docs\NeoCore\Examples\lookup.nc
```

The [lookup example](Examples/lookup.nc) prints 42 twice. `map.try_get` returns false on the second call and leaves the previous output unchanged. This distinguishes a missing key from a stored zero. Pass an existing writable variable with `out`.

Scripts can use built-ins and whatever the host registers. For a game script use the supplied host schema with `--check`. Running the standalone console does not create a camera, scene or game services. The host guide describes the lifecycle and callbacks.
