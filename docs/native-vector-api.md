# Vector arguments and results

Choose the accessor from the registered type. All components use 32-bit
floats. A quaternion and a four-component vector have different orders.

| Script type | Component order | C++ host read | C kind | Unity scalar read |
| --- | --- | --- | --- | --- |
| `Vector2` | x, y | `call.Vector2(i)` | `NC_VECTOR2` | `AsVector2()` |
| `Vector3` | x, y, z | `call.Vector3(i)` | `NC_VECTOR3` | `AsVector3()` |
| `Vector4` | x, y, z, w | `call.Vector4(i)` | `NC_VECTOR4` | `AsVector4()` |
| `Quaternion` | w, x, y, z | `call.Quaternion(i)` | `NC_QUATERNION` | `AsQuaternion()` |

## C++

For a [host callback](../NeoSource/NeoCoreHost.h) registered with a
`Vector3` argument and return type, read and return a value by copy.
Argument indices start at zero.

```cpp
bool Raise(NeoCore::HostCall& call)
{
    auto point = call.Vector3(0);
    point.y += 1.0f;
    call.ReturnVector3(point);
    return true;
}
```

For a script result, check `result.ok()` and the expected
`result.value.kind()` first. `result.value.asVector()` returns a pointer
into the [scalar](../NeoSource/NeoCore.h). Copy the components before
replacing or destroying the scalar. For an output parameter, use the
matching writer such as `call.OutVector3(index, point)`.

## C

The [C bridge](../Unity/NeoCore/NeoCoreC.h) takes the capacity in floats.
Use the registered type for a callback or check `NcResultKind` or
`NcValueKind` before interpreting the components. A successful read
returns 1. Check the return value before using the buffer.

```c
int32_t Raise(void* userData, NcHostCall* call)
{
    (void)userData;
    float point[3];
    if (!NcHostVector(call, 0, point, 3)) return 0;
    point[1] += 1.0f;
    NcHostReturnVector(call, NC_VECTOR3, point);
    return 1;
}
```

Use `NcResultVector(result, buffer, capacity)` for a call result and
`NcValueVector(value, buffer, capacity)` for an owned value. A buffer
with room for four floats covers every type in the table.

## Unity

Use [HostCall.Argument](../Unity/com.neocore.unity/Runtime/NeoCoreBindings.cs)
and the [scalar conversions](../Unity/com.neocore.unity/Runtime/NeoCoreValues.cs).
They convert between NeoCore quaternion order and Unity's x, y, z, w order.

```csharp
using (var arg = call.Argument(0))
{
    var point = arg.AsVector3();
    point.y += 1.0f;
    call.Return(NeoCore.Unity.Scalar.From(point));
}
```

## Verification

With `NEOCORE_BUILD_UNITY_BRIDGE=ON` and tests enabled, run
`ctest -R "neocore_unity_(boundary|integration)_regression" --output-on-failure`
in the build directory. The [managed smoke test](../Unity/NeoCore/ManagedSmoke.cs)
also checks vector conversions.
