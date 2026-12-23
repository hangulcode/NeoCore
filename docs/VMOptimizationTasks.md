# VM optimization tasks

Open proposals based on dev at `37e34a3`. No speedup has been measured.
Track each change independently so regressions can be isolated.

## 1. Array foreach

- [ ] Bind the element reader once for each array loop.
- [ ] Compare indexed reads with advancing a cursor by a fixed stride.

The loader in [NeoVMProgram.cpp](../NeoSource/NeoVMProgram.cpp) selects
`ForEachPath::ArrayScalar` for numeric and boolean arrays. Each successful
step of [ForEach](../NeoSource/NeoVMWorker.inl) then switches on
`array->_elementType`. Vector2 already uses a direct read.

Carry the declared storage kind through lowering to the loader, or select
the reader on loop entry when only the buffer reveals the width.
`NOP_JMP_FOREACH` already uses its three operands for the jump, collection
and iteration slots. Consider a specialized runtime opcode with per-frame
cursor state. Keep mutable state out of shared instructions.

Stride alone cannot select conversion. Both compact numeric formats use
four bytes, but int32 needs sign extension and float32 needs widening.
Packed booleans need bit indexing. Check bounds and mutation before
dereferencing a cursor. Avoid caching an address across buffer relocation.

Test empty, singleton and nested loops, break and continue, mutation,
negative int32 values, float32 rounding and packed bits across byte boundaries.

## 2. List and map copies

- [ ] Precompute copy policies for statically known slots.

[CollectionAccess](../NeoSource/NeoVMWorker_Handlers.inl),
[TypedMapRead](../NeoSource/NeoVMWorker_Typed.inl) and some foreach paths
call `PolicyOfType` before `CopyByPolicy`. Bind each applicable policy at
load time. Keep existing scalar shortcuts and preserve field-specific
policies when a record field is selected at runtime.

Test overwriting owned references, self-assignment, nulls, missing keys,
wide vector copies and cleanup after errors. Check live allocation counts.

## 3. Vector3 and Vector4 array addressing

- [ ] Use a fixed two-slot stride where the opcode or iteration plan proves it.

[Typed array reads and writes](../NeoSource/NeoVMWorker_Typed.inl) and
wide array foreach use [VectorAt](../NeoSource/NeoVMArray.h), whose
`VectorStride()` distinguishes Vector2 from wider vectors. Use a shared
two-slot address helper for proven wide accesses. Keep the generic helper
for callers that need it and retain bounds checks.

Test first and last elements, neighboring values, component write-through
and foreach copy isolation. Compare optimized assembly for the full VM.

## Validation

Run the CMake regression suite and checksum checks for each change.
Follow [Benchmarking](Benchmarking.md) for approved timing runs. Compare
identical builds, record executable code size and dispatch offsets, and
check unrelated workloads for regressions.
