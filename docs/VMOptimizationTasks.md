# VM optimization tasks

These tasks started on `dev` at `37e34a3`. Compare each change independently
and check the combined build against the original baseline.

## 1. Array foreach

- [x] Select the physical read mode for each loop when loading the program.
- [x] Compare indexed reads with advancing a cursor by a fixed stride.
      The cursor was slower, so the loop keeps the index.

[BindForEach](../NeoSource/NeoVMProgram.cpp) verifies the array layout against
the iteration variable. [ForEach](../NeoSource/NeoVMWorker.inl) uses the
instruction's low four bits. Int64, float64 and Vector2 share a
one-slot copy. Wide vectors use two slots. Int32 needs sign extension,
float32 needs widening and packed booleans need bit indexing. A separate
reader function called indirectly on every step slowed numeric iteration
in the trial.

The loop keeps an index and a mutation version in its own frame.
`reserve()` can replace the buffer without changing the version or length,
including through another reference to the same array. Always resolve the
current buffer after checking mutation and bounds. Keep mutable iteration
state out of shared instructions.

The handler separates containers and value widths by comparing ranges of
`ForEachPath`. A static assertion next to the enum fixes the order. Moving
those comparisons into `constexpr` helper functions made MSVC reassign
registers across the whole dispatch loop and added about 300 instructions, so
the comparisons stay in the handler.

Test empty, singleton and nested loops, break and continue, mutation,
alias writes after reserve, negative int32 values, float32 rounding and
packed bits across byte boundaries.

## 2. List and map copies

- [x] Precompute copy policies for fixed list elements and map keys and values.

[ListLayout](../NeoSource/NeoVMList.h) and [MapLayout](../NeoSource/NeoVMMap.h)
derive policies when a layout is built from type metadata, loaded from an
image or created by the host. Scalar shortcuts stay in place. General
copies still dispatch on the policy. [CollectionAccess](../NeoSource/NeoVMWorker_Handlers.inl)
uses the linked field offset and copy policy for a constant record field.
Named or dynamic fields use the record layout. Fixed sequences select a
one-slot, two-slot or owning copy at load time. Set iteration copies integer
keys directly and uses the stored ownership policy for strings.

Test overwriting owned references, self-assignment, nulls, missing keys,
wide vector copies and cleanup after errors. Check live allocation counts.

## 3. Vector3 and Vector4 array addressing

- [x] Use a fixed two-slot stride for proven wide reads and writes.

[Typed array accesses](../NeoSource/NeoVMWorker_Typed.inl) and wide array
iteration use [WideVectorAt](../NeoSource/NeoVMArray.h) after checking the
index. Callers that need a typed view, including the debugger, use VectorAt.

Test first and last elements, neighboring values, component write-through
and foreach copy isolation. Compare optimized assembly for the full VM.

## 4. Set lookup

- [x] Check the result and key types of `set.contains` when loading the program.

[PatchStorageOps](../NeoSource/NeoVMProgram.cpp) selects the direct path only
when the prepared call returns `bool` and its key matches the declared set
element. At run time the handler checks the receiver for null and passes the
key slot to `SetInfo::Contains`. Null receivers use the common API error path.
Set elements are `int`, enum or `string`, so `SetAlloc` rejects other storage
types and the set has no general hash path.

Test null receivers and keys, discarded results, nested calls and lookups of
strings that are not interned.

## 5. String concatenation

- [x] Keep the text pointer, byte count and character count in separate locals.

[handle_STR_ADD](../NeoSource/NeoVMWorker_Handlers.inl) previously returned
them in a structure and copied it after choosing the operand order. MSVC wrote
the fields separately and read them back with wider loads. The processor
cannot forward such stores, so each concatenation waited for them. Check the
generated code for this pattern when adding small structures to a handler.

Test every operand type on both sides, null strings, appending to the
destination and strings with several owners.

## Validation

Run the CMake regression suite and checksum checks for each change.
Follow [Benchmarking](Benchmarking.md) for approved timing runs. Use
`measure.py --vm` for focused cases and the standard suite for unrelated
workloads. Compare identical build options, record executable code size and
dispatch offsets, and check the per-round ranges before drawing conclusions.
