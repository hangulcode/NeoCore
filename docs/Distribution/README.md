# NeoCore scripting

Start with [language basics](Language.md), [running scripts](Runtime.md) and the [built-in reference](../API/NeoCore.md).
SDK packaging generates the language guide and built-in reference. Those two links work in the installed SDK. In the source repository, see `docs/ScriptAuthoring.md` and `docs/API.md`.

Examples are UTF-8 `.nc` files. Run the commands from the installed tools directory.

```powershell
.\Tools\neocore.exe --check .\Docs\NeoCore\Examples\lookup.nc
.\Tools\neocore.exe --file .\Docs\NeoCore\Examples\lookup.nc
```

The [lookup example](Examples/lookup.nc) prints 42 twice. `map.try_get` returns false on the second call and leaves the previous output unchanged. This distinguishes a missing key from a stored zero. Pass an existing writable variable with `out`.

The [scalar math example](Examples/scalar_math.nc) computes a distance,
limits a step and checks the remainder of a division by zero. It prints
5, 1 and 1. In both execution modes `math.fmod(x, 0.0)` now returns NaN.
See the [migration note](Changes.md#scalar-math-calls-and-zero-divisors).

For an integer stack, use `list<int> pending = [];`, then
`pending.append(42);` and `int value = pending.pop();`. Check that
`pending.len() > 0` before popping when the stack may be empty.

The [list swap example](Examples/list_swap.nc) exchanges two rows, removes
two elements and decodes a struct. It prints 2, 1, 3 and 4.

The [struct row example](Examples/rows.nc) prints 10 and then 7. The local
value keeps the original health after a function changes the list element.

Scripts can use built-ins and whatever the host registers. For a game script use the supplied host schema with `--check`. Running the standalone console does not create a camera, scene or game services. The host guide describes the lifecycle and callbacks.

When updating a C++ host schema, check that `SaveFile` succeeds before running
`neocore --host host.json --check game.nc`. An [inherited member conflict](Changes.md#host-schema-export)
leaves the previous file in place, so the console would check the script
against the old registrations.
