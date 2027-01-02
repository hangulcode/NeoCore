# Compiler-owned storage and lifetime

NeoCore's storage migration moves type selection and ownership planning to the
compiler. Its goal is payload-only copies and stores for statically typed VM
slots, without an allocation test, a type switch, or a repeated type-tag write.
The VM execution model, script value semantics, and public host API remain intact.

## Eight-byte representation

`VarInfo` is an eight-byte, untagged payload. Its `_type`, `_vecCount`,
`_unused` and `_vecX` members are removed, and a size assertion enforces this.
VM frames, globals, constants, closure captures and vector-array elements use
this payload directly.

| Language value | Payload representation |
| --- | --- |
| int / float / bool | Integer, binary64 or boolean payload |
| Vector2 | Two inline float32 components |
| Vector3 / Vector4 / Quaternion | Two adjacent slots holding four float32 components |
| string / collections / struct / owned builtin object | Pointer to the corresponding owned representation |
| host object | Non-owning object ID; the host resolves and validates it on access |
| function | Zero for null, encoded named-function ID, or aligned closure pointer |
| coroutine | Pointer to its execution context |

Vector2 occupies one slot. Vector3 occupies two, with the last component
set to zero. Vector4 uses xyzw order and Quaternion uses wxyz order.
These values copy directly, including when both components of the first
slot are zero. They require no vector allocation, release or detachment.

`V4_MAKE` and `QUAT_MAKE` each read four consecutive float operands in
constructor order. Both use the same two-slot copy. The compiler resolves
field names to component indices, so `w` is index 3 for Vector4 and 0 for
Quaternion.

`NeoArrayElementType` identifies the element type in both the image and
`ArrayInfo`. The interpreter and JIT allocate arrays using the type encoded
by `ARRAY_V4_NEW` or `ARRAY_QUAT_NEW`. Each type has matching `GET` and `SET`
operations, including when updating a single component. The loader rejects
a mismatched operation even when both element types occupy two slots.

A lexical block tracks its local declarations by index in the function's
debug scope table. The compiler stores the name and scope before adding
the index to the block. On exit, including exception unwinding, the block
sets the end instruction only for indices it registered. If adding an index
fails, the incomplete table is discarded with the failed compilation.

Images and debug metadata use logical slot numbers. At load time, `CellLayout`
computes a prefix sum of slot widths for each frame, global block, capture
layout and call window. The loader checks operands and selects storage paths
using the logical types, then rewrites slot operands to physical offsets
before reordering comparisons or combining instructions. Jump distances,
field indices, immediate values and argument counts keep their original
units. The return value starts at offset zero. Its width determines the
offset of the first argument. Global cells and constants share a direct
window of 65,535 places. The loader shifts the base pointer once and
converts the encoded numbers into signed 16-bit distances. The ordinary
access path then adds a distance to that pointer. Extended instructions
use a 32-bit index relative to the original base. See
[operand distribution](StaticTyping.md#instruction-encoding).

For a component write to a named wide vector, the compiler keeps the
destination as a slot when the variable has no captures. It evaluates the
right-hand side first. An assignment or prefix expression returns the
stored float32 component, while a postfix expression preserves the old one.
A captured variable with component writes retains its existing single-value
cell and snapshot behavior. That cell stores the components inline.
Vector2 keeps its existing lowering.

Image version 0181 extends the required `CLYT` chunk with each array's physical
element type and the key type of each set. It also describes list elements,
map keys and values, record fields and the element kinds of list fields. The
loader checks numeric row instructions against these descriptions, including
standalone images. The public loader also checks the full type registry.
Older bytecode must be recompiled.

The loader reads the compiler's slot declarations and policy bytes, verifies
them and resolves operations before execution. The low four bits of `argFlag`
select sub-operations within each instruction family. Frame and global values
have no companion type arrays. Release programs retain external signatures,
exported globals and physical offsets for addressing. Debug programs also keep
declarations for named values. Closure layouts carry copy and release policies
and can outlive the originating program.

Null owning references use a zero pointer, and null host objects use a zero ID.
Numeric bits are never inspected as an ownership state. A function slot uses the
low bit to distinguish a named-function ID from an aligned closure pointer; this
is a representation choice within one checked function type, not a dynamic
language type.

## Compiler and call layouts

Image version 0162 carries `SLOT` layouts, function result storage, `CALL`
plans, and one slot-info byte per frame slot (low nibble: storage policy; bit 4:
temporary). After the arguments, the exporter groups blocks containing
references by ownership policy, then places blocks containing wide vectors
without references, followed by single-slot payload blocks. Hidden loop
slots and aggregate windows move together. The serialized prefix still
includes wide vectors. The loader trims this prefix to the first and last
reference, keeping trailing vector blocks outside the frame initialization
and release loops. Cleanup skips value slots inside a mixed block. Programs
share these arrays across instances and recursive calls. The loader validates
serialized plans and slot info. Older images must be recompiled
and host libraries rebuilt. Loop constant hoisting moves numeric constants used
inside loops into hidden frame slots before inference runs; each function keeps
its (slot, constant) pairs so that inference still resolves a struct field key
that was hoisted, instead of binding the read result to an unrelated kind.
Hoisting also rewrites the source operands of typed numeric instructions
(arithmetic, comparisons, comparison jumps and conversions, taken from the
typed-op metadata), so loop arithmetic with constants runs with local operands;
the runtime handlers read such operands through a single frame base.

Before assigning physical slots, the exporter drops temporary slots that no
remaining instruction, aggregate window, range descriptor, capture, or debugger
name references. Named locals are retained, and contiguous operand groups stay
intact. This is compiler-time compaction; loading does not rewrite frame layouts.
Operand fields that happen to contain a temporary's number conservatively keep
that slot, so compaction never depends on an incomplete opcode whitelist.

Image version 0165 records the result storage policy in each `RETURN` instruction's
`n3`, plus bit 4 when arguments, locals and temporaries are payload-only, the
result is payload-only or absent, and the function has no captures. An absent
void result may retain a boxed slot descriptor without forcing ownership work.
The loader first verifies the saved bit using that single-slot rule. It can
then set the bit in the execution copy for a capture-free frame whose
arguments, locals or temporaries include two-slot vectors and whose other
slots are single-slot payloads. This path requires an absent or single-slot
payload result. It skips ownership cleanup and capture synchronization.
A two-slot result keeps the full return handler and its width-aware copy.
Coroutine completion, async-wait restoration, caller closure restoration
and debugger boundaries use the normal return protocol.
Other returns use the recorded policy without a slot-info lookup.

Image version 0166 adds accumulating scalar container reads (`LIST`, `MAP_INT` and
`MAP_STR` with `I64` or `F64` values): `n1 += n2[n3]`. The compiler emits one when a
statement `x += c[k];` writes a plain variable and the right side is exactly one
element read into a temporary, which replaces the read, the in-place add and the
temporary. Compound expressions whose value is used, widened elements and field or
cell targets keep the separate instructions. The element lookup, bounds and
missing-key errors and the wrapping integer add are those of the two instructions.
String-key map reads hit interned keys through a pointer-returning lookup; null,
non-interned and missing keys go through one out-of-line helper so the hot handler
carries no call.

Image version 0168 introduced calls to built-in APIs through their registered signatures.
The compiler emits the link name and the loader binds it to a body index
(`NATIVECALL` for functions, `APICALL` for methods). Every API call selects its
call plan with `PREPARE_CALL`; the earlier direct-compute opcodes for pure math
natives and the method opcodes for `len`, `contains`, set operations and array
`append`/`resize`/`reserve` were removed. An `out` argument occupies an ordinary
argument slot of the plan: the runtime leaves that slot in place when it releases
the window, and the following `MOV` takes ownership of it.

Selected math functions can run without a full call frame. When they need
a prepared window, the worker temporarily points at it, runs the registered
body and restores the caller on exit. Only functions that read their arguments,
write their result and always succeed without calling script or switching
contexts qualify.
For methods marked `ApiLeaf` in the built-in table, the loader marks the
linked `APICALL` using the slot-location bit freed by replacing the method
name with its API index. The bit comes from the running library and is
absent from the image. Both the interpreter and JIT run the registered
body once with the prepared window as its argument and result base.
The worker restores the caller's pointer even if allocation throws.
Normal window cleanup releases discarded results and arguments. A failed
call keeps its plan for error cleanup and never retries the method.

`list.append` (both forms), `list.pop` and `list.len` use this path for all
element types. The JIT can still read the length directly. A leaf method
may allocate or report an error but must never reenter script, suspend,
switch coroutines or move the VM stack. Methods that invoke script, such
as `list.sort`, retain the native frame.

Functions and methods have separate entry points. The direct
[map and set lookups](#maps-and-sets) run before method dispatch.
These lookups and leaf methods skip window cleanup only when the plan
has no owned slots. Both paths always clear the active plan.

Image version 0170 introduced direct access to an `int`, `float` or `bool` field of
a script struct in a list. Enum fields use the same storage as `int`. For
eligible expressions such as `rows[i].hp` and
`rows[i].active = true`, a single instruction looks up the row and reads or
writes the field. The VM borrows the row within a single dispatch, avoiding
an owning temporary. A scalar field read can write directly into a call argument
slot once no later argument can call another function. The loader checks that
slot against the actual call's arity and the function signature or prepared
argument layout. An earlier argument before a nested call retains its temporary. Writes still evaluate the right-hand side first, then
the list and index once each. Null and bounds checks, integer wrapping and
whole-struct copy semantics are unchanged.

The compiler can emit these instructions when the index is in a local slot
and the zero-based field number fits the encoding.

| Field access | Field numbers |
| --- | --- |
| Read or assign an `int` or `float` | 0–63 |
| Read or assign a `bool` | 0–31 |
| Update a numeric field with a standalone `+=` or `-=` statement in one instruction | 0–15 |

For a standalone numeric `+=` or `-=` on fields 16–63, the compiler uses
`ROW_LOAD`, typed arithmetic and `ROW_STORE`. The sequence reuses one
numeric temporary and the original list and index operands. It preserves
right-hand side evaluation order and evaluates the index only once.
The image format and the field mask of each instruction stay the same.

Other field numbers and assignments whose results are used retain the general
access sequence where a single operation cannot preserve their semantics.
The encoding does not restrict the number of fields a script may declare.

The `ROWS` chunk encodes the storage kind of each addressable field in two
bits, covering up to the first 64 fields of a row. The loader checks the
operands and field access against the saved layout. Loading a full program
image also checks that layout against the static type table.

For a program with type metadata, the loader records each verified row
instruction's list type before relocating frame slots. It replaces the
logical field number with the field's physical slot in the executable copy,
including both instructions in a runtime pair. The image still stores logical
field numbers. Only changed operands need a reverse mapping for the debugger.
Row reads, assignments and updates check the row index and the single-slot
region before indexing the payload directly.

Version 0175 introduced `ROW_LIST` for an indexed numeric list field such as
`rows[i].items[j]`. A single instruction handles a read or a standalone
`=`, `+=` or `-=` on an `int` or `float` element. The outer list must be a
variable, and both indices must be simple variable or integer literal reads.
Effectful indices, other element types and assignments used as expressions
retain the general sequence. A write evaluates its right-hand side before
looking up the current row. The existing inner list is updated in place,
including through aliases. Both levels still check null and index bounds.

The optional `RLST` image chunk records the outer list type, two index slots,
zero-based field number (0–255) and storage flags. A signed 16-bit instruction
operand selects a descriptor. After 32,768 descriptors further accesses use the
general sequence. The loader checks the slots against the owning frame and
globals. A full program image must also match the declared field and element
types. No instance or row pointer is saved in the table.

String concatenation reuses the destination's buffer when the destination holds a
string that nothing else references (reference count one, not interned) and the
right operand is not that string: `s = s .. x` appends in place, and any other
`s = a .. b` rebuilds the buffer. Integer operands are formatted straight into the
destination, and the character count of the result is the sum of the operands'
counts unless the right operand starts with a UTF-8 continuation byte, in which
case it is recounted. Aliases, arguments, captures and constants hold their own
references, so they never see an in-place change.

For a statement `s = s .. a .. b ...`, consecutive joins can write directly
to `s` when no right operand reads `s`. A branch may enter at the first join.
Entry into a later join prevents this rewrite. With intervening calculations,
the compiler can build the suffix separately and append it once. Operands
still evaluate from left to right and a failing operand leaves the final
assignment undone.

Simple list and map reads, vector components and enum formatting need no
extra reference to the accumulator. The same applies to `string.upper`,
`string.lower`, `string.len` and `math.fixed` when evaluating the receiver
and arguments cannot change it. Calls that might change the variable keep
the original value in a temporary. A flag on the final `SADD` marks that
temporary's last use. If the destination and temporary still own the same
string exclusively, the VM releases the temporary and applies the ordinary
append rules. Otherwise it reads the saved value. Both execution modes use
the same handler. The flag survives saving and loading an image.

Each VM string stores one code point index and the corresponding byte
offset. [String operations](API.md#strings) share that position. Equal byte
and character counts let `sub` and `find` use byte offsets directly. For valid
UTF-8, `codepoint` can also return the ASCII byte directly. Otherwise the VM
can seek from the closest of the start, saved position and end of a valid
string. `find` counts code points only from the requested start to the match.
Each `foreach` iterator keeps its own position.

Creating a string, reusing a pool node or writing a concatenation resets
both offsets. The length scan records UTF-8 validity. Concatenation propagates
validity unless the join needs a recount. For malformed host text, slicing
and searching count an invalid byte as one position. `codepoint` returns
`-1` if decoding fails at or before the requested character. The VM stores
no buffer pointer in the cache and allocates no per-character index.

Float operands use the same [formatter](../NeoSource/NeoNumberFormat.h) as
`print`, `string(value)` and the debugger. It decomposes binary64 into an
integer significand and a power of two. Integer scaling retains a rounding
digit and tracks any nonzero discarded remainder. This gives one ties-to-even
rounding step before choosing fixed or scientific notation. The formatter
uses bounded stack buffers, with six significant digits for display and
17 for `math.tostr`. Neither output path queries or changes the host locale.

When the destination and left operand are strings and the right operand is
an integer, the loader sets sub-operation 1 in the low four bits of the
executable `STR_ADD`. That path reads the payloads directly and formats the
integer into a local digit buffer. It still checks for a null prefix and shared
or interned destinations. Image instructions retain sub-operation 0. The loader
rejects preselected forms and the debugger restores the original operation.

Copy and clear instructions carry their storage policy in the low four bits of
`argFlag`: `MOV` (twelve policies, two immediate forms, and a boxed fallback that
the exporter counts), `LOADK` and `VAR_CLEAR`. A `MOV` from a call result with the
modifier bit transfers ownership instead of copying. The exporter resolves
call-window slot kinds from the active `PREPARE_CALL` plan, so window writes are
policy copies rather than generic moves.

Known reference copies and releases operate directly on eight-byte payloads with
the compiler-selected pointer type. They retain the source before releasing the
destination, including self-assignment and shared-object aliases. Tagged boundary
values are constructed only when a container must enter a destruction/cycle queue
or an existing host-facing slow path needs one. Synchronous native-to-script calls
keep parent registers in a C++ local snapshot per invocation, so nested comparators
cannot overwrite an outer call's restoration state.

The compiler assigns compatible temporary slots. Since image version 0171,
`I64_ARITH` and `F64_ARITH` also cover fixed numeric destinations. The loader
checks the destination against the slot layout. Arithmetic, numeric copies
and immediate stores write only the payload, including in fused operations.
Numeric declarations skip redundant initialization in the frame prologue.
Reference locals start empty. Arguments retain the values set by the caller.

The compiler records one call plan per call site after the argument expressions
have finished, so nested argument calls cannot overwrite already evaluated
arguments. `PREPARE_CALL` selects that plan at run time. The loader identifies
the range of slots that may own references. The worker normally clears that
range before copying arguments so that numeric data from an earlier frame
cannot be released as a pointer.

For up to 15 simple copies from outside the window, the loader records the
copy count and a two-slot argument mask in the two unused operands of
`PREPARE_CALL`. Each copy must fill the next argument in order and match its
storage policy. Only payload and vector copies qualify. The fast interpreter
normally copies one or two slots per argument according to the mask.

After slot relocation the loader checks for a contiguous run of at least two
local arguments at the start of the sequence. If any remaining arguments
are single-slot locals and the source range ends before the destination,
the loader stores the prefix argument count in the low four flag bits and
replaces the mask with the prefix slot count. The fast interpreter copies
that range once, then reads the remaining locals individually. The original
instructions remain available for branches, debugging and budgeted execution.
The serialized instruction format stays unchanged.

If the copies lead directly to an eligible math call, the loader checks the
linked body, arity, slot types and result destination. A negative mask marks
a call whose inputs can stay in their original slots. The fast interpreter
reads them there and writes the result after consuming all inputs, using the
same math helpers as the registered body. No argument acquires ownership.
A vector result can overwrite an input once all components have been read. Discarded results, output parameters and computed
arguments keep the ordinary call sequence.

A direct call to a named script function whose parameters and result are all
payload kinds (or void) emits no `PREPARE_CALL` at all: the plan still exists
for the exporter, which activates it at the recorded code position, but nothing
at run time needs it. Calls to natives, function values, anonymous functions and
calls that pass or return owned values keep the instruction. The caller copies
arguments into the window; a single computed argument may be produced directly
in its window slot. Script entry then clears only the callee's owned block and
selects its fixed layout without clearing the arguments. The callee releases the
arguments and its owned block on return. Native calls release the owned range
according to the plan, preserving pending results and output arguments. Numeric
slots outside that range can retain data until the next write. The VM holds one
execution reference per running or waiting script coroutine, independently of the caller's `coroutine.resume` window. Closing a
waiting ancestor releases its window and removes the ancestor from the resume
chain. The child retains its frame and returns to the nearest surviving caller.
Yield and return release the execution reference after switching stacks.
If the restored call window still owns that task, the execution reference
can be dropped without adding a cycle candidate. When releasing the first
argument of a native call such as `coroutine.resume` or `coroutine.status`,
the VM checks for a direct, non-transferring copy from a caller slot outside
the window. It reads that slot again in the restored frame. If the same
task is still there, dropping the copy leaves its owner in place and adds
no [cycle candidate](GarbageCollection.md#what-a-slice-does). Existing
candidates remain queued. A changed source, an unproven copy or the loss
of the original resume window uses the regular release path for that
reference. No slot address is saved across a stack move or suspension.
Cancellation and error unwinding release all such references after clearing
the frames. A host suspension keeps those references across garbage collection.

Each script coroutine and HTTP request records the ID of its creating worker.
Reset replaces the worker even though the public instance ID stays the same.
A suspended HTTP callback stores a position in that worker's completion queue.
The VM checks ownership before switching stacks so resuming a task cannot
consume callbacks from another queue.

Async dispatch enters one `void(bool,string)` callback frame before assigning
the response string to its owned argument slot. Returning from the callback
resumes dispatch at the same stack depth. A suspended HTTP wait borrows the
request held by the submission or completion queue. The VM clears that pointer
before invoking any callback. Under the HTTP lock it selects the wait result
and the last completion in the batch, including an empty batch. The execution
context retains the return instruction, result slot index and batch boundary
across suspension and nested callbacks. `system.async_poll()` shares the
dispatcher and has no result slot. Named and captured callbacks use
the same argument contract. A call without arguments to a function defined earlier whose
whole body returns one global is folded by the parser into a policy copy of that
global, so no call plan or instruction exists for it; a top-level return clears
the selected plan before the host reads the result slot.

An owning frame has a list of physical offsets with release policies. Normal and
early returns transfer the result and synchronize captures before releasing
arguments, locals and temporaries. A discarded result forwarded straight from
a call window is also released. Payloads and inline vectors require no release.

For errors, cancellation, coroutine cleanup and instance teardown, the same
visitor walks saved script and native frames, the current frame, owning return
slots and pending call windows. A call may finish before the instruction that
takes its result or output arguments. The loader records these instruction
ranges. When execution stops inside a range, the visitor uses the saved next
instruction to recover the window plan. Normal dispatch does no extra bookkeeping.
Moving an owned reference clears its source. Stack cleanup runs before the
frame records are discarded.

Copy/store instructions encode their storage policy at compilation. Owned copies
retain the new pointer before releasing the old pointer. Host object IDs have a
separate non-owning policy and still require validation on engine access. Return
instructions preserve results and captures before releasing local ownership.

The compiler records native signatures for the API global lookup and receiver
validator in each [headless binding](HeadlessHost.md#implement-selected-members-in-nc).
The lookup returns a non-owning host ID. Storage inference needs that signature
even when no script expression reads the API global directly.

## Scalar call inlining

When loading a program without debug information, the loader can expand a
direct call that returns a single payload to a local slot. It copies up to
ten instructions from a leaf function and relocates its local operands into
the caller's outgoing window. Eligible bodies can use arithmetic, conversions,
forward branches and scalar reads from arrays and lists. Captures, owned slots,
nested calls, suspension and backward branches keep the usual call path.

Each caller can expand up to 63 instructions. The combined expansions cannot
exceed the original instruction count. The program owns the copies and shares
them across instances. The loader encodes the one-based offset in six unused
flag bits of the runtime `CALL_L`. The 32-bit function ID, original instruction
positions and serialized image stay unchanged.

The fast interpreter reserves the same stack space as a normal call and
executes the expansion without pushing a call frame. If an instruction fails,
the worker reconstructs the original frame and instruction position before
recording the error. Debugging, profiling, execution limits and cancellable
jobs retain the original call boundaries. Both JIT tiers reserve space
for the same expansions before selecting additional leaves during code
generation. The JIT can also return constants or globals and read numeric
and boolean row fields. The row index is always a local slot, even when
the corresponding operand flag bit is part of the field number.
With budget left, the JIT may also inline one nested scalar call or a
wrapper around a supported math built-in. The inner frame starts at the
outer function's outgoing window. Both call positions are available when
a guard restores the frames. A short early return may share the outgoing
window when its first condition leaves the arguments unchanged. String
selection has a separate check for one owned temporary. It borrows the
list element only during comparison and leaves the temporary uninitialized
outside the live frame. See [JIT execution](Jit.md) for size limits, math
signatures and guard recovery.

## Execution stack growth

Each execution context owns a contiguous value stack. A fresh stack starts
at 128 slots, or the configured limit if smaller. Before entering a function
the worker checks `base + frameCells + outgoing`. The loader counts physical
slots for the widest outgoing call, including two-slot vectors. The check
precedes the frame push, so instructions inside the frame can use the cached
base pointer and fixed offsets. The configured limit defaults to 51,200
slots and does not change with the initial allocation. A repeated call needs
one comparison against the slots remaining in the current context's previously
reserved range. When a call needs more slots, the worker calculates the exclusive
end in 64-bit arithmetic before checking the limit. Native calls record their
window before invoking the API so a coroutine switch preserves each context's
own high-water mark.

When a frame does not fit, the worker requests the larger of twice the
current size and the required slot count, capped at the limit. A request
above the limit fails with `call stack overflow`. Growth allocates the new
array before releasing the old one, transfers the slot bytes without
changing reference counts, and zeroes new slots. The worker refreshes the
stack address, size and frame pointer together. If allocation fails, the
old storage remains available to unwind the execution.

The interpreter counts active executions per thread at `CNeoVMWorker::Run`
entry. This covers host calls, top-level execution, resume and synchronous
callbacks such as sort comparators. The guard restores the count on every
exit, including suspension and error. The worker also tracks reentry into
its own context to preserve frame windows, execution limits and debugger
state. Script-to-script calls push VM frames inside the current loop and
consume no additional [host reentry depth](HostBindings.md#synchronous-reentry-depth).

A stack pointer is valid only until the next possible growth or context
switch. Script returns already record slot indices. An async wait saves
the index of its boolean result, and dispatch resolves its argument window
again after entering the callback. Native reentry restores the caller
before resolving the destination operand of a built-in call. No instruction
or image format changes are needed.

Call, closure, native and async records allocate on first use. Each stack
publishes capacity changes directly to the pool counters. Ordinary returns
keep storage for reuse. [Forced collection](GarbageCollection.md#pending-work-and-page-trimming)
releases idle buffers after frame ownership has been cleared.

## Remaining tagged boundaries

`BoundaryValue` is a tagged value with room for two slots, used by host transfers,
native scratch values and GC work queues. A borrowed `ValueRef` uses either
the shared identifier of a fixed representation or the tag of a boundary
value. Host transfers validate the signature before writing a payload.

## Local lifetime

Numeric values are initialized by their declarations; a frame prologue must not
zero them again. Owning reference slots start empty so that a skipped declaration
or a failing initializer can be cleaned safely. Assignment retains the new value
before releasing the previous value, including self-assignment and aliases.

Named declarations that are alive at the same time have distinct slots, including
shadowed names. When a lexical block closes, the slots of its declarations return
to a free list of the function, and a later declaration of the same exact type and
storage kind takes one. The hidden state of a `for` or `foreach` loop is returned
and taken as one group with the loop variables. A declaration of another type never
takes such a slot, so a fixed slot has one storage and cleanup policy throughout
that frame. A declaration in a shared slot behaves as a declaration executed again
in a loop: it replaces and releases the previous value, and a function-entry
initialization cannot substitute for that release. A declaration without an
initializer resets its default value on each execution. Hidden slots for closure
captures and hoisted loop constants are not shared. Captured and otherwise escaped
values keep their own ownership.

When allocating a capture slot, the compiler reads the type checker's write
information for the corresponding factory parameter. Missing information
means the capture may change. If a later call or getter can reenter the same
closure, the compiler preserves an already evaluated writable capture in a
typed temporary. For a collection the temporary holds the original reference.
Frame layout remaps the slots and retains the same write information for the VM.

The temporary allocator reuses a fixed slot only for the same exact type and
storage kind. Boundary scratch values retain explicit ownership metadata. Reusing a
physical stack region for a different function is handled at the call boundary,
not by changing that function's immutable slot policy. Cross-type local
slot reuse would require compiler-proven lifetime transitions and cleanup on every
control-flow edge; it must not be introduced merely because lexical blocks differ.

Before returning, the VM preserves the result and synchronizes surviving closure
captures, then releases that frame's remaining owned values. Numeric slots are
absent from the cleanup list. Errors and cancellation release the same ownership
exactly once. Suspension retains the frame and its values until it resumes or is
cancelled. Closure synchronization must never run after its frame was released.

## Global lifetime

Global layouts belong to the shared program; global values belong to each
instance. Reassignment releases the previous value immediately. Instance reset
and destruction release all instance-owned global references. Returning from a
function, sleeping, or cancelling a call does not reset globals. Program-owned
constants and other instances' globals are not part of instance cleanup.

Storage copies, result transfers, host writes and cleanup maintain a direct
global owner count on each potentially cyclic object. A global slot counts
once even after self-assignment. The count is part of the existing ownership,
so releasing the last global can immediately destroy an object or queue it
for cycle detection.

A record, list or map read can establish an indirect path to a global.
This includes iteration, `try_get` and host reads of stored children.
Each cycle-capable object has a 32-bit slot number, initially zero.
The VM allocates a table entry only when it learns a path. Each entry
uses four 32-bit words for its generation, parent slot, parent generation
and last path check. The last word holds a 30-bit revision, one bit
distinguishing a broken path from a verified path and one bit recording
whether the slot has ever been a parent in its current generation.
A direct global at the root has no parent.
The table stores no object pointers or counted references. If allocation
fails, the collector can still traverse the object normally.

Removing an observed link retires the child's slot before releasing the
reference. Losing the last direct global owner retires its slot as well.
A reused slot has a new generation, so a descendant cannot follow a stale
link to a different object. A slot whose generation wraps stays retired.
Retiring a slot advances the success revision only if it has served as a
parent and either represents a direct global or still matches its recorded
parent's generation. A generation mismatch means an earlier retirement
already broke every recorded path through this slot. Retiring it still
clears the parent flag and advances the slot generation, even when the
success revision stays the same.

Reads only link children without a valid path. A write to a fixed record
field can move a link to another field of the same parent. The VM checks
the parent slot and generation before comparing fields. Overwriting a
different field that still holds the same child preserves the recorded
link. A write can move a valid link to another parent only if the new
parent is a direct global or the child has never served as a parent in
this generation. Both cases prevent loops in the path table. A child
with its own direct global owner stays a root.

Two flags in `CycleState` share a 16-bit word with a 14-bit field code.
The code is the physical slot offset plus one, so wide fields are
accounted for. Zero means the location is unknown, as for a movable list
element or map entry. Removing an unknown location conservatively drops
a matching parent link. Recording fields leaves the object size and
entry size unchanged. Writes can establish more entries than reads alone.

Removing a child cannot invalidate its own ancestors. If the recorded
parent still has the same generation and its path was verified in the
previous revision, the VM carries that result into the new revision.
One slot number per VM identifies the highest ancestor confirmed so
far on that path. For each lookup step the VM can verify up to two
more parent links from that slot, checking generations as it goes.
This lets it catch up with a lookup that starts several levels higher
on the same chain. The lookup has no depth limit. It checks each
unverified link until it reaches a known ancestor, a direct global or
a broken link. The next success revision replaces or clears the saved slot.

A failed lookup marks each visited slot up to and including the child
whose parent generation no longer matches. It leaves the parent slot alone
because that slot may already belong to a different object. Other lookups
can stop at any marked ancestor. The VM keeps the links so that restoring
one parent can restore the paths of its descendants.

The VM tracks a separate failure revision. When an object with a current
failure gains a direct global owner or a verified parent, the VM advances
the failure revision if the object has served as a parent. This invalidates
cached failures across the VM while preserving successful checks. When
either revision wraps, the VM clears only the corresponding results and
keeps the links.

Each reserved entry costs 16 bytes and contributes to `scratchBytes`.
Ordinary collections retain the table for reuse. Forced trimming releases
unused trailing slots up to the last occupied or still referenced slot,
including the entire table when no entries remain. A suspended scan continues
to account for edges it already visited if ownership changes.

Collection layouts also carry an acyclic flag computed from the complete
type graph after compilation or image validation. It is independent of the
runtime flag for stored container children, which host checks still need.
Neither the bytecode format nor the slot width changes. See
[avoiding unnecessary traversal](GarbageCollection.md#avoiding-unnecessary-traversal).

## Current migration status (2026-11-07)

The eight-byte payload, compiler-owned frame/call layouts, the owned-slot prefix,
policy-carrying copy instructions and frame-walk cleanup are implemented. The
opcode-family and in-place arithmetic changes are retained; the loader expands
the numeric families into one-byte runtime opcodes so the dispatch loop selects
each operation with one switch. The general fusion pass was removed on
2026-11-08 because it was slower than plain dispatch. Three-operand integer
arithmetic (add, subtract, multiply, bitwise operations and shifts by 0-63) and
integer comparison jumps whose right operand is a 16-bit integer constant become
immediate forms that carry the value in `n3`. The loader rewrites subtraction
as addition of the negated constant. Subtracting `-32768` keeps the original
constant slot because `32768` does not fit in a signed 16-bit operand.
Division and remainder keep their zero check and are not converted. Payload copies between local slots and integer
or float immediates stored into a local slot get dedicated opcodes that read no
policy or location bits. Loop-constant hoisting leaves such immediate-eligible
integer constants in place. Since 2026-11-10 the loader also executes frequent
adjacent instruction pairs with one dispatch, such as local payload copies and
local immediates before another copy or a local call and `k * c + i` index
arithmetic (the rules and the current list are described at the end of this
section). A range loop starts with a signed comparison that skips the body
and increment when the start is greater than or equal to the end. At the
bottom, `JMP_FOR` increments the counter in place and jumps back to the
body if the new value is below the end. A `continue` targets that increment.
The loader marks a pair on its first instruction.
The second remains a valid branch target, and disassembly shows both
original instructions. Images with debug information
keep one instruction per dispatch so breakpoints stop on every instruction. The
pair list was chosen from dynamic adjacent-opcode counts of the benchmark suite
and a game project's headless run. Math functions are ordinary built-in API calls
(since image version 0168); they no longer have a direct-compute path.
Nested `&&`/`||` groups inside an `if` or `while` condition (`a || b || c`,
`a && b || c`) compile to direct branch jumps like the top-level group instead of
producing a boolean that is tested again; only a `||` group under `&&` still needs
its own value. In script, native and selector calls, arguments that are not
followed by an argument containing a call are computed straight into their
call-window slot (numeric operations and typed container reads take the slot as
their destination; other values are moved once) instead of through a temporary;
arguments before the last nested call still go through temporaries because that
call reuses the window. The argument effect scan reads a typed IR reference's own
effect bits instead of treating every reference as a possible call. Named `int`,
`float` and `bool` constants (including another module's public constants) enter
the typed IR as literals, like string constants; as untyped legacy expressions they
were assumed to have side effects, which copied every local read before them and
the receiving global container of an indexed access such as `g[f * K + r] = v`.
Payload copies from a global variable or the constant pool into a local slot have
their own load-time opcode, and the loader restricts the first operation of a pair to the safe or
guarded cases below. Generic policy copies are not paired. Reads of
`int`, `float` and `bool` arrays run inside the dispatch loop instead of calling an
out-of-line handler. A comparison of a `bool` with a `true`/`false` constant compiles
to a test of the value itself (`x == true` is `x`, `x == false` is `!x`), and a
conditional jump on `!x` becomes the opposite jump on `x` instead of a separate
negation instruction (debug compilations keep the negation so instructions and
source lines stay aligned).

Since 2026-11-11 a conditional expression writes each branch straight into the
variable it initializes or is assigned to (`int m = a > b ? a : b;`) instead of a
temporary that is copied afterwards, and its condition compiles to a compare-and-jump
like an `if` condition. Returning from a frame with owned slots skips the slots
that are still null. `NeoVMTypedOps.h` lists the load-time groups in
`NEOCORE_RUNTIME_PAIRS`, `NEOCORE_RUNTIME_ARRAY_PAIRS`,
`NEOCORE_RUNTIME_ROW_PAIRS` and `NEOCORE_RUNTIME_CHAINS`.

- A group contains two to five instructions. The loader
  marks only the first instruction. Each later instruction remains a valid
  branch target and may itself start another group.
- Eleven pairs and one three-term dot product share `NOP_RT_PAIR`. Three jumps to a range-loop test
  share `NOP_RT_TO_FOR` (unconditional, integer equality and float less-than).
  For each opcode, a nested switch selects the variant from the low four bits
  of `argFlag`. The upper bits retain operand locations and comparison inversion.
  Pair and chain rules match the specific jump variant.
- In the fast interpreter a floating-point multiply followed by an add
  shares a dispatch. The multiply stores its rounded result before the add
  reads its operands. The controlled interpreter visits the two instructions
  separately so each counts against the instruction budget.
- For a three-term dot product, the loader checks the full sequence of
  multiply, multiply, add, multiply and add in the same function. All three
  right factors must share a base address (local or global) and the other
  operands must be local. The fast interpreter selects that base once and
  executes all five instructions in order, storing every intermediate result.
  The controlled interpreter still steps through each instruction.
- Two array pairs bypass the nested switch. `NOP_RT_PAIR_ARRAY_F64_GET_ARRAY_F64_GET`
  executes two consecutive `float` array reads. `NOP_RT_PAIR_ARRAY_BOOL_GET_JMP_FALSE`
  reads a `bool` array element and branches if it is false.
- The five row pairs keep separate opcodes because numeric reads use the low
  six bits for the field number and boolean reads use five for the field and
  one for the access mode. The four chains also keep their own opcodes.
- Every instruction but the last must be unable to transfer control or re-enter
  the VM. It is either unable to fail (`IsPairFirstOpcode` covers payload copies,
  immediates, wrapping integer arithmetic, float arithmetic and call preparation) or
  a checked scalar array access or struct-list field read
  (`IsPairGuardedFirst`). The handler continues only after the access succeeds.
  A null receiver or an index error ends the group at the failing instruction.
  The loader checks every rule against these two predicates.
- A numeric row read can precede a second numeric row read, a local call or an
  integer equality branch to a loop test. Two adjacent reads reuse the row only
  when the list and index slots match and the first result overwrites neither.
  Both fields are checked in order. A boolean row read can precede a false
  branch. Boolean stores never start this pair.
- A conditional jump whose target is a range-loop test (`if (...) continue;`, an
  `if` that ends the loop body) performs the test in place when it jumps; integer
  equality and float less-than have this form.
- The groups cover array stores and index arithmetic that end a loop body, `x += a + b`
  before the loop test, array reads feeding a call, another read, an equality jump or
  a `bool` jump, `a * b / c + d`, and loop entry with an immediate start and a global end.
- A handler that continues into a large body (call, return, loop test) joins one
  shared copy of it. The plain `JMP_FOR` and array-read handlers keep their own
  bodies: as join points their fast paths picked up register reloads for the
  worst incoming path.
- Keep the final three entries of `eNOperation` in the order `NOP_NONE`,
  `NOP_ERROR`, `NOP_MAX`. `NOP_NONE` marks the absence of an operation.
  Only `NOP_ERROR` is an image instruction. `NOP_MAX` bounds the table.
  The half-open interval
  `[NOP_RT_BEGIN, NOP_NONE)` is reserved for runtime specializations.
  Add image operations before this interval and runtime variants inside it.
  Keep switch cases in numeric order after macro expansion, with
  `default` last. Moving `NOP_ERROR` changes its encoded byte, so update
  the image version when changing the runtime opcode count too.
  Opcode numbers 21 and 35 remain reserved in 0189. The loader rejects these
  numbers, executable `NOP_NONE` and the obsolete collection write modifier.
- Version 0189 separates the Quaternion constructor and array operations
  from Vector4. Array element codes 5 through 8 now select Vector4, Quaternion,
  int32 and float32 respectively. Recompile all earlier images from source.
- Version 0188 stores the read-only `for` counter and exclusive end in two
  consecutive integer slots. Recompile earlier images from source. The loop
  uses the existing integer comparison and `JMP_FOR` opcodes.
- Version 0187 stores three consecutive integer slots for `for` loops. They hold
  the visible variable, the next value and the exclusive end. `JMP_FOR` advances
  by one. Recompile 0186 images after migrating any explicit steps.
- Version 0186 requires support for the optional start position in
  `string.find`. Recompile 0185 images from source.
- Version 0185 adds the optional `FUNT_INIT` function. It writes folded values
  and type defaults on instance creation and reset. Zeroed slots already
  represent the defaults of dynamic scalars, vectors and nullable references.
  Quaternion identity, struct fields and boxed vectors require explicit
  preparation. The loader checks the entry and its helper calls. Creation
  and reset require `FUNT_INIT` to complete without suspension. Function 0
  keeps all dynamic initializers and ordinary statements in order. Only
  this second phase receives [top-level execution limits](Embedding.md#suspension-and-lifetime).
  The instruction size is still eight bytes. Recompile 0184 images from source.
- Version 0184 adds `FUNT_INTERNAL` for compiler-generated helpers. The function
  kind still occupies one byte. Only `FUNT_EXPORT` records serialize a public
  name. Instructions remain eight bytes and keep their opcode numbers. Recompile
  cached 0183 images from source.
- Version 0183 adds extended global access, records global types in slot
  order and lets repeated calls share a 16-bit preparation plan index.
  The code length and byte positions use unsigned 32-bit fields. VM call
  frames and debug locations refer to instruction indices. Regenerate
  cached 0182 images from source.
- Version 0182 stores the 32-bit script function ID in n23 of CALL and
  FMOV1. Their destination is n1. The callee signature supplies the direct
  call's argument count. RETURN uses the active frame and reserves n2 as
  zero. Function values stored in a collection use FMOV1 followed by a
  collection write. Recompile cached 0181 images.
- Version 0181 records array formats and set keys once per declared type.
  The loader distinguishes 32-bit and 64-bit buffers even when their values
  occupy identical VM slots. The opcode numbers and outer container version
  stay unchanged. Recompile cached 0180 images.
- Version 0180 removes five redundant local and static-key variants and
  combines integer and floating-point stores for lists and both map key
  types. The low four bits of a numeric store select integer (0) or float (1).
  The loader verifies the value slot before execution. Updating an existing
  element copies eight bytes. Inserting a new map entry also uses the selected
  value type. There are 88 non-runtime opcode numbers including `NONE` and
  `ERROR`, plus 75 runtime opcodes. `NOP_MAX` is 163. Recompile older images
  because the numbering changed, including the image sentinels.
- Version 0179 requires collection layouts in every image. Instructions still
  use the same opcode numbers and eight-byte format.
- Version 0178 groups the inline vector tags at 8, 9 and 10. Owned types
  start at `VAR_STRING` (11). The previous string tag (9) now identifies
  a Vector3, so recompile images containing string constants or string
  `switch` keys along with all other older images.
- Version 0177 keeps one-byte opcodes and eight-byte instructions. Its 96
  image opcodes and 75 runtime opcodes brought `NOP_MAX` to 171.
- The loader resolves the name in a function-style `NATIVECALL` to an API
  index and marks it linked.
  Saved images cannot supply that linked form. The compiler already requires
  integer range-loop bounds, so they need no conversion instruction.

Scalar array bodies inlined in the dispatch loop report failures through one
out-of-line function, and the inlined float-to-int conversion and `int32` range
check no longer use 64-bit immediates: the compiler kept those constants in
registers across the whole loop and reloaded them after unrelated handlers.
Property hosts no longer sweep their scratch window; a host
getter or setter must not leave owned values in VM stack slots. No performance
claim is made for this storage migration without a fresh paired benchmark.

## Collection execution

Array search and fill select the storage representation once per call.
Search compares expanded values, preserving 64-bit integer precision and
the distinction between a float32 value and its unrounded input. Fill checks
and converts its argument once, then copies the components for each vector.
It leaves the constructor's fill value intact for subsequent growth.

The loader verifies each foreach destination against the source layout.
It binds one of fourteen paths in the low four bits of the execution copy.
The array paths select one slot, two slots, a packed bit, sign extension
from int32 or widening from float32. A loop reloads the current buffer after
checking the mutation version and index because reserve can move it.
Lists and maps use separate paths for plain, wide and owning copies.
Sets copy integer keys directly and retain strings. Text has its own path.
The iterator and mutation version stay in the frame. Saved instructions
and debugger listings retain the original operand flags.

### List storage roles

The compiler and full image loader bind the destination type of each list
allocation to a sequence or a fixed record. Compiler cells have a distinct
single-value role and remain transparent to the debugger. Cloning preserves
the source layout. Host builders supply a fixed layout before insertion.
Standalone bytecode carries its own descriptors. All roles share lifetime
and cycle tracking.

A typed list has a single declared element kind. Its inline and heap buffers
use the element width of one or two eight-byte slots. Growth transfers ownership without retaining
moved references, and removal clears the duplicate tail without releasing it.
Numeric and vector lists copy values at their declared width on assignment,
append and filled growth. A fill value borrowed from the list is copied before
growth can move its source. Shrinking clears the discarded slots so regrowth
starts with zero values. Immediate and deferred teardown skip the entire
element range for these lists. Numeric searches use the stored payload.
Each layout records whether logical indices directly address physical slots.
Scalar list indexing and iteration use this flag after bounds checks.
A list of structs holds one reference per row.
`list.swap` validates both indices before narrowing them to storage offsets.
It exchanges the full slot range for each element, including both slots of a
wide vector. No reference counts change. Distinct positions advance the
mutation version once, so iteration, sorting and suspended GC traversal see
the reordering. `remove_swap` uses the same exchange and lets the shrink
advance the version.
Individual element views are borrowed only until the next storage change.

### Fixed records

A struct type owns one shared field descriptor and the indices of its
reference-owning fields. When every field occupies one slot, its field number
is its slot index. Only records containing Vector3, Vector4 or Quaternion need
an offset table. These records keep single-slot fields first and two-slot
vectors last, preserving declaration order within each group. Every scalar
slot index is therefore at most its logical field number and fits the same
row instruction operand. Constructors, field access by name, serialization
and ownership traversal still use declaration order. A record uses the total
width of its fields, with up to four slots inline.
Field slots have no mutable tags. The descriptor survives the originating program through shared
ownership. Records share the VM lifetime header and cycle traversal with
lists, while record construction and destruction use their fixed layout.
For a nonempty struct containing only numbers, enums, booleans or vectors,
the compiler emits a call to the existing list clone operation inside the
generated copy helper. The runtime allocates an independent record and copies
its physical slots in bulk when the layouts match and no field owns a
reference. The physical slot count includes both slots of wide vectors.
Structs with nested records
or references retain the generated field assignments, including recursive
copies of nested records and shared references to collections.

### Maps and sets

The loader binds map key and value declarations from the destination slot.
A set built from a list takes its element declaration from the list.
The compiler supplies a typed empty list for a zero-argument set constructor.
Clones and set operations preserve that choice. Enum keys use integer storage.

A typed map entry holds an eight-byte key and one or two value slots.
The entry payload is 16 bytes for Vector2 and 24 bytes for Vector3, Vector4
or Quaternion. A typed set entry holds one slot.
Bucket arrays, collision links and pool bookkeeping have separate costs.
Entry addresses remain stable across rehashes. The VM counts and trims the entry pools. Iteration,
reference cleanup and cycle traversal read entries through the owning
collection. Map literals, indexed writes, host insertion and JSON decoding
all retain a null value when the map value type permits it. Replacing a
reference with null releases the old reference and keeps the entry linked.
`remove(key)` unlinks the entry.

The interpreter and JIT use the existing method call window for
`map.contains` and `map.try_get` on integer and string keys. After the
null receiver check, the VM matches the registered method, key type,
boolean result and, for `try_get`, the output type and `out` mask.
Matching calls use the typed key lookup directly and skip the native frame
save and restore. Other methods and unmatched layouts use normal dispatch.

A hit depends on the presence of the entry, including one with a null
value. On a `try_get` hit the VM records the same global ownership path
and uses the same value copy as the ordinary method. Window cleanup
preserves the output slot for the caller's writeback even if the boolean
result is discarded. A miss leaves the output slot untouched.

### Generic writes and allocation failure

Internal collection writers validate fixed keys and values before interning,
releasing an old value or linking a new entry. The typed scalar instructions
retain their direct stores. Maps and sets acquire node storage before changing
a collision chain. A pending node and a newly interned key are reclaimed on
failure. A successful reserve may still change the bucket capacity.

### Read-only struct arguments

For a direct script call, the compiler can omit the struct clone for a named
local or parameter. The callee's body must already have been checked. Writes
to a parameter or its fields, increments, decrements, captures and `out`
uses prevent that parameter from being marked read-only. Recursive calls and
calls checked before the callee's body retain the usual copy rules.

The compiler checks all arguments before deciding which copies to omit.
A later write to the same variable, including a nested field assignment or
`out` argument, preserves the earlier argument's snapshot. Globals, fields,
indexed elements, loop variables from `foreach`, captured variables and
calls through function values keep their existing rules. Host and built-in
calls are unchanged.

The existing call window holds a counted reference for the call. No new
bytecode or runtime write check is required. Returning the parameter still
copies it. Collection fields continue to refer to shared containers.

### Fresh record transfers

Positional and default constructors and script functions produce independent
struct results. The compiler transfers each result to its first destination
without a second copy. This includes calls through function values, lambdas
and function fields. A script function can forward such a result with
`return Read();` without cloning it again.

The callee still copies a named struct, field or indexed element at
`return`. Assigning a saved result to another variable copies it as usual.
Constructor arguments follow their field types. Nested structs retain value
semantics and collection fields share their referents.

`pop`, `remove` and `remove_swap` hold the removed element until the list
releases it and the return slot takes ownership. For a struct the compiler
can therefore transfer this result directly to its first destination.
`system.jsonDecode` and `system.jsonDecodeLenient` also return newly allocated
structs on success. The variants with fallback values retain their previous
copy rules, as do host calls and indexed reads of rows still in the list.

### Collection copies

Script `clone()` and the host [`Scalar::Clone()`](Embedding.md#programs-instances-and-values)
use the same VM operation for lists, maps, sets and arrays. It creates a new
outer container and preserves the source layout. Arrays keep their saved fill
value. The compiler no longer emits separate loops for cloning lists or maps
of structs. The VM copies record fields by value, using an explicit stack for
nested records. Collection fields keep their original storage. A host
`Retain()` shares a collection without traversing its elements.

### Read-only row iteration

A list or map `foreach` can read fields from the current record without a
clone. The checker allows scalar, vector and nested field reads, numeric
conversions, math built-ins, collection lengths and writes to typed arrays.
It also checks receivers, indices and arguments. For example, an argument
that calls script code prevents borrowing even inside `math.sqrt`. The VM
still retains the row and checks structural changes during iteration.

When borrowing is unsafe, a non-debug loop can save individual field values
at the start of the iteration. A local declaration such as `Unit u = units[i];`
inside a function can use the same storage plan. The initializer evaluates
the list and index once. The compiler saves the distinct scalar and vector
fields before later expressions can change the source, even if the first
read follows a call. These values occupy typed frame slots. There is no
additional test on writes in the VM or JIT.

For streamed function bodies the layout pass records the field indices by
declaration position before the emitter releases each statement. A write to
the variable, a capture, a whole-record use, a field requiring a nested
record or collection, or more than 16 distinct fields keeps the normal copy
when borrowing is unsafe. The field limit bounds extra frame storage per
row. Debug builds keep the full local visible to the debugger. Nested structs
retain value semantics and collection fields retain their shared storage.

### List growth

Non-struct lists grow in one VM resize operation. An explicit fill goes
directly to the built-in. The default-fill helper supplies a typed value.
Numbers, booleans and Vector2 use bulk stores. Wider vectors copy two slots per element. Other elements
acquire their own references to the fill value. Growth snapshots the fill
before reserving storage and advances the mutation version once.
Struct lists still copy each new element independently. Existing images
can continue to call the original length-only entry point.

### Allocation plans

The loader validates collection sizes and destinations before linking each list
or map allocation to a count and a shared layout. It reuses the verifier's
function ownership table. The worker reads the plan by index without searching
slot or type tables. The negative index only exists in loaded code. Images keep
their original nonnegative counts and eight-byte instructions. A linked listing
uses the owning program to recover the count. Standalone images supply the layout through `CLYT`.

### Typed boundary values

Host builders and JSON decoding use the declared list element, map key and
value, set element or record fields. Each program caches layouts by type ID
on first use. Records allocate all fields together and initialize them by
index, including nested defaults and copies. Copies retain independent record
values and preserve references to nested collections. Typed JSON decoding writes into these slots directly from the parser document.
Encoding reads the original typed storage directly. Arrays keep their dedicated
element storage.

### Writes through host struct properties

The compiler records the field indices from the assignment target to the
nearest owning host property. A generated write helper holds the getter
result in a typed local, updates the nested field using its declared type
and passes the updated record to the setter. A vector component uses the
width of its containing vector. The expression returns the field result or
the previous value for a postfix update. An indexed collection element or
another host property ends the field path. Such writes leave the enclosing
record alone. See [struct-valued properties](HostBindings.md#struct-valued-properties).

### Hash table lookup and cleanup

Fixed integer and interned string keys select the comparison before traversing
a collision chain. The same probe supports lookup, insertion and removal with
a predecessor. Bulk cleanup chooses the
owning slots once per table. Numeric pairs and numeric sets return their nodes
directly to their pools. Strings, closures, nested containers and other owning
slots retain normal release handling. Clearing detaches live nodes before
releasing references.

The VM shares live string keys through a weak, open-addressed table. Maps and
sets keep the original content hash and bucket order. Only the shared table
mixes the hash again to choose its starting slot. This spreads out keys that
arrive in map traversal order during JSON decoding or remain together after
bulk deletion and a resize.

When the last reference to a key is released, the VM scans forward to the
next empty slot. It moves a pointer into the gap only if the search for that
key would cross the gap, including when the search wraps around the table.
Surviving strings keep their addresses. The table holds no extra references.

### Hash table capacity after deletion

Maps and sets use the same policy. The VM checks capacity after unlinking a
present key, releasing its payload and decrementing the count. A failed
lookup leaves the table untouched. Each successful removal advances the
mutation version once, including when it moves the bucket array.

- Tables of up to 32 buckets retain their storage for reuse.
- Above 32 buckets, a removal that leaves at most one entry per eight
  buckets triggers a shrink. With surviving entries the new capacity is
  the smallest power of two at least twice the remaining count, with a
  floor of 32 buckets. Growth still requires exceeding 75% occupancy.
  For example, deleting down to 128 entries in 1,024 buckets shrinks the
  table to 256 buckets. It grows at 193 entries and shrinks again at 32.
- Removing the last entry or clearing a nonempty table releases the
  bucket array if its capacity exceeds 32. A reserve request can be
  superseded by a later deletion. Clearing an already empty table does
  nothing.
- Shrinking transfers existing payload pointers. If the smaller allocation
  fails, the deletion stands and the old array still indexes every survivor.

The first iteration step remembers the first occupied bucket. Subsequent
deletions cannot populate an earlier empty slot, so a fresh traversal can
skip that empty prefix. Insertion, rehashing and clearing reset the search
position. This avoids rescanning the prefix when a loop repeatedly takes
the first key and removes it. A structural change during an active
`foreach` still invalidates the iterator.

### Operation counts for the collection changes

These historical Windows x64 checks through 477e847 used identical small scripts with counters in
separate Release builds. The baseline was 86f07be. Both builds produced the
same script outputs. Counts describe the operations in these examples only.

| Script operation | Counter | Baseline | Updated |
| --- | --- | ---: | ---: |
| Construct 100 two-integer records | Record allocations | 200 | 100 |
| Append 100 new records and sum their first fields | Record allocations | 300 | 100 |
| Read two records in 100 loops, including setup | Record allocations | 204 | 2 |
| Grow an integer list from zero to 1,000 with a fill | Append calls | 1,000 | 0 |
| Clear an integer map and an integer set with 100 entries each | Entry release calls | 300 | 0 |

The updated list growth used one bulk fill. Clearing still returned all nodes to
the pools. Decoding and cloning a two-entry string-to-integer map used two
tagged nodes for the raw JSON object and four fixed nodes for the result and
clone. The baseline used six tagged nodes. These checks did not measure time.
The subsequent [direct JSON decoder](JSON.md#direct-typed-decoding) removes
the raw VM map from this example. The two result nodes and two clone nodes
remain fixed.

## Validation

Regression coverage must include alternating functions with different slot
layouts, recursion, repeated allocation/reassignment, self-assignment, partial
initialization failures, closures, suspension/cancellation, host reentry, global
reset, and shared-program instance isolation. Check live allocations while the VM
is still alive: its final emergency sweep can hide retained references.

Block tests cover shadowed names with different storage kinds, repeated owning
declarations, null defaults, conditional declarations, break/continue, early
returns, failures in alternate branches, and captures that outlive their blocks.
They also check that live ownership stays bounded inside a running loop.

`neocore_storage_regression` checks these lifetime rules in normal and debug-info
images. Its optional `--stress` mode runs ten million allocating script calls and
ten million numeric script calls, validates the result, and compares live owned
objects before the caller returns. This is an untimed correctness check, not a
performance benchmark. Allocation counters are explicitly refreshed before each
snapshot; a cached counter after cancellation is not evidence of a leak.

Serialized images preserve compiler-produced layouts and storage choices. The
loader validates them; it does not infer new optimizations. Disassembly and debug
locations remain tied to source operations. Timed benchmarks require separate
user approval and compare the complete current worktree against the new build.
