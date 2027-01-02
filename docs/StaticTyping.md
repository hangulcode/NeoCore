# NeoCore static language

NeoCore is an independent, statically typed language derived from NeoScript.
This document separates the agreed language design from the initial implementation.
The shared execution backend is implementation infrastructure. Its dynamic source
syntax and APIs are not evidence that a feature is accepted by the NeoCore frontend.

**`.nc` is the canonical NeoCore source extension.** Dynamic `.ns` samples and their
tools belong to the [NeoScript repository](https://github.com/hangulcode/NeoScript).
The [VS Code extension](../Tools/vscode-neocore/README.md) provides completion,
hover, signature help, Go to Definition, a document outline, diagnostics and DAP
debugging.

## Source encoding

NeoCore accepts UTF-8 with or without a leading byte order mark (BOM).
The compiler checks the entry file and each imported module before combining
their source. A raw NUL byte (`0x00`) is forbidden everywhere, including in
comments, string literals and unused declarations. The compiler also checks
compile-time definition values before tokenizing them.

The first malformed UTF-8 sequence or NUL byte stops compilation. A NUL produces
`NUL character is not allowed in source`. The diagnostic points to the first
offending byte in the original file. Lines and byte columns start at 1. The
leading BOM consumes no column, and CRLF, LF and CR each count as one line break.

Convert UTF-16 and legacy encodings such as CP949 to UTF-8 before compiling.
A UTF-16 BOM does not enable automatic conversion.

## Instruction encoding

The instruction remains eight bytes: one opcode byte, one flag byte, and three
16-bit operands (the last two may form a 32-bit immediate or index). The flag
layout normally reserves bits 0-3 for an opcode-specific sub-operation, bit 4 for an
opcode-specific modifier, and bits 7/6/5 for the local-storage selection of
operands n1/n2/n3. Sub-operation values are independent between opcode families.

Direct script calls (CALL) use n1 for the return destination and n23 for the
signed 32-bit function ID. The compiler checks the argument count against the
declaration. The loader reads it from the target function table when sizing the
call window. Indirect and native calls still carry their argument count.
FMOV1 uses the same destination and ID layout. RETURN uses the active frame,
reserves n2 as zero and retains the result policy in n3.

Array construction and writes that return a value each use one primary opcode.
Bits 0-3 select the array element type. `Vector4` and `Quaternion` have
distinct codes for construction, reads and writes. The loader checks each
operation against the declared array type. Array reads and plain scalar
stores retain their dedicated opcodes. Lists, integer-keyed maps and string-keyed maps each
have one numeric load opcode and one numeric store opcode. Sub-operation 0
selects an integer and 1 selects a float. The loader checks the destination
of a load and the source of a store against that selection. The VM copies
the eight-byte payload directly and uses the selected type on map insertion.
Accumulating reads retain separate integer and floating-point operations.

Direct field instructions for lists of structs use `n1` for the scalar value,
`n2` for the list and `n3` for a local index. The index always refers to a frame
slot, so these instructions can use bit 5 along with bits 0-4 to encode the
field number and operation. See [TypedStorage.md](TypedStorage.md) for the
selection rules.

Arithmetic and comparison families retain their statically checked input types.
Arithmetic sub-operations select addition, subtraction, multiplication, division,
remainder, bitwise operations, shifts or negation. Comparison sub-operations select
equality, inequality and ordered relations; the modifier can negate the result
without changing unordered floating-point behavior. Calls and foreach reuse the modifier within their own
opcode contracts.

For binary `I64_ARITH` and `F64_ARITH`, bit 4 selects an in-place update:
`n1 op= n2`, with `n3` and its local flag zero. The arithmetic sub-operation is
unchanged; no primary opcode or additional sub-operation is allocated. Negation
and conversions do not support this modifier. After slot relocation, the exporter
packs only operations whose destination and left input identify the same storage
slot. This preserves snapshots and evaluation order. Disassembly uses names such
as `I64_ADD2 [S.9] += [S.14]`. Instructions still occupy eight bytes.

Standalone updates write only the numeric payload: their destination is also a
checked numeric input. See [TypedStorage.md](TypedStorage.md) for the current
storage migration and its untagged eight-byte representation.
Integer overflow, division errors, shift validation, and floating-point behavior
are unchanged. This is an encoding/execution change, not a measured speed claim.

The old per-operand immediate flags are removed. MOVI and MOVF retain their
opcode-defined immediate payloads, and LOADK retains its constant-pool index.
The compiler keeps all three operands as 32-bit integers through optimization.
It counts instructions by index, so the width of an intermediate instruction
does not limit the size of the executable code. The exporter narrows direct
operands when it writes the final eight-byte instructions.

Constants and global cells share 65,535 direct operand values. The remaining
value is reserved for a missing operand. If the total fits, every entry is
direct. Otherwise constants get 32,768 places and globals get 32,767, with
unused places going to the other side. For example, 10,000 constants and
90,000 one-cell globals use 10,000 direct constants, 55,535 direct globals
and 34,465 globals accessed through extended instructions. A wide vector
occupies two adjacent cells and must fit entirely to use direct access.

The compiler keeps native link names in the direct pool. It uses a 32-bit
index in `n23` for `LOADK`, `LOADG` and `STOREG` where needed. Expansion
updates branch targets, switch cases, call positions and debug scopes. The
compiler checks the resulting branch distances before encoding.

The following limits apply across all imports in either debug mode. The
image size, available address space and memory may impose smaller limits.

| Item | Limit | Where the error points |
| --- | --- | --- |
| One string literal | 32,767 UTF-8 bytes after decoding escapes | Opening quote |
| One identifier | 32,767 UTF-8 bytes | Identifier token |
| Distinct source files | 65,536 including the entry file | First import of an additional file |
| Function slots | Signed 32-bit count including top-level code, optional global preparation, generated helpers and lambda bodies | Function declaration or source of generated code |
| Global variables | 858,993,459 including native globals, before other image data | Global declaration or image size check |
| Constant pool | 1,073,676,288 entries before other image constraints | Addition of a distinct constant or image size check |
| Function parameters and call arguments | 1,024 per list | First excess parameter or argument |
| Function type parameters | 1,024 per type | First excess parameter |
| Captures | 4,096 per lambda | First excess capture |
| Struct fields | 1,024 per struct | First excess field |
| Complete program image | 4,294,967,295 bytes including the container, code, tables and debug data | Image generation |
| Relative branch | −32,768 to +32,767 VM instructions from the next instruction | Enclosing control statement |
| Nested `coroutine.resume` calls | 64 per active chain at runtime | The resume that would enter level 65 |

A literal containing only three-byte Hangul syllables fits up to 10,922 of
them. Split longer text into literals joined with `..` or load the text at
runtime. Each literal has its own budget. The byte limit also applies to
names after module rewriting, including any generated prefix.

A global declaration needs at least five bytes of storage metadata. The
constant count follows from the compiler slot range [65536, 1073741824).
The counts are independent ceilings and cannot all be reached together.
A call frame stores the return byte offset from the start of the code in a
32-bit word. Each instruction occupies eight bytes, so bit 0 can record a
closure caller and bit 1 an asynchronous wait. Bit 2 is reserved. The VM
clears all three bits before adding the offset to the code base. This covers
every instruction in a 32-bit image. Headers and tables also consume space.

Generated functions occupy the same slots as named functions. A struct
needs construction and copy helpers and can also have a default initializer.
A lambda needs a factory and a body. A long branch can exceed its range even
when each statement is simple. Moving part of the body into a function can
shorten that branch. For an `else if` chain the diagnostic points to the `if`
whose branch exceeded the limit. See also [nesting and chain limits](#nesting-and-chain-limits)
and [slot and call limits](#slot-and-call-limits).

Encoding, validation, disassembly and debugger stepping must interpret the
same opcode/sub-operation pair. When an image is loaded, the numeric families
(integer and floating-point arithmetic, in-place arithmetic, conversions,
comparisons and comparison branches) are expanded into one-byte runtime-only
opcodes that never appear in an image, so the VM dispatch loop selects the exact
operation with one switch and the handler body is fixed by a template argument.
The loader also replaces a range branch whose test value and both bounds are
all `int` or all `float` slots with a runtime-only typed range branch that
compares payloads without building typed views; mixed operand types keep the
generic range branch. The dispatch loop itself keeps only the frequent
instructions (copies, branches, calls and returns, runtime numeric opcodes,
typed element access and map lookups); every other opcode is handled by a
separate non-inlined function, which keeps the loop small enough for the
compiler to hold its registers and lay out each handler without shared tails.
The loader rejects a numeric family operation if it cannot select an execution
opcode. This includes in-place updates. Integer arithmetic and comparison jumps
with a 16-bit constant right operand, local payload copies and local immediate
stores also get load-time opcodes, and frequent adjacent groups of two to four
instructions (copy and immediate staging before copies and calls, index arithmetic,
scalar array accesses before a call, a jump or the loop test) execute with one
dispatch while the later instructions stay in place for incoming branches; a group
whose leading array access fails stops there with that access's error. Debug images
are not grouped. A statement `x += c[k];` on a list or map of
`int` or `float` compiles to one accumulating read instruction instead of a read
and an in-place add. A statement `s = s .. a .. b` with consecutive joins and
no later read of `s` can write each link directly into `s`. Disassembly maps runtime opcodes
back to the image form. Combined operation keys remain compiler and validation metadata.
Invalid sub-operations are rejected when loading an image. Existing images must
be regenerated: this transition introduced image version `0163`, and version
`0164` followed when global getter folding moved from the exporter into the
parser and the loader stopped accepting the exporter's folded copy form. This
transition preserves evaluation order and value-dependent runtime failures; it
is not a performance claim.

## Implementation boundary

Internal checks follow [the runtime contract rules](RuntimeContracts.md): compile-time
contracts use debug assertions, while nullable values, external boundaries and
value-dependent failures retain runtime checks.

The frontend tokenizes source, builds typed expressions and statements,
collects function signatures, and checks types before producing typed IR and a
transitional backend statement skeleton. The checked program then runs on the
existing bytecode VM. This is not a dynamic compatibility mode for NeoCore source.
Unsupported syntax and unknown types are compilation errors; they do not fall back
to untyped compilation. Generated backend source is an implementation artifact.
Backend helper, temporary, host-binding and IR marker names begin with `$neocore_`.
Generated helpers also use this prefix for every parameter and local variable.
Declarations, references and typed IR storage records share the same internal
name. The backend can then substitute file constants without replacing a
helper parameter or local, even in code generated for an imported module
or a host property write.
The `$` character is not valid in NeoCore source identifiers or host schema names;
only the checked backend compilation accepts these internal identifiers. User names
beginning with `__` remain valid. Literal strings and comments do not affect the
internal prefix.

When lowering an expression immediately after `return`, `else`, `in` or
`case`, the compiler keeps the keyword separate from a generated name
or number. For example, a lambda can lose the parentheses around `hp`
in `return(hp);` while retaining the space needed in `return hp;`.

The typed execution path preserves the VM's instruction dispatch, call frames,
and value storage. Two arithmetic primary opcodes select int64 or binary64 payloads;
the sub-operation selects the operation. A conversion family handles integer-to-float
widening and explicit float-to-integer conversion. Mixed arithmetic still emits the
conversion before the floating-point operation. Overflow, divisor and shift-count
checks are unchanged. Literal folding can eliminate an instruction entirely.

Numeric comparisons use one value opcode and one branch opcode. In each,
bits 0–2 select `==`, `<`, `<=`, `!=`, `>` or `>=` (0–5). Bit 3 selects
binary64 instead of int64. Bit 4 independently inverts the result for a negated
condition or a branch on false. The five numeric primary opcodes represent 42
valid combinations. The loader rejects undefined combinations before dispatch.

The compiler evaluates both operands from left to right. The loader selects
dedicated runtime handlers. Integer `!=`, `>` and `>=` use `==`, `<=` and `<`
respectively with the inversion bit toggled. For floats only `!=` uses inverted
equality. The loader swaps the evaluated operand slots and their location bits
for `a > b` and `a >= b`, giving `b < a` and `b <= a`. These forms preserve NaN
behavior and the original inversion bit. Disassembly restores source operand
order. Only an original float `<` qualifies for fusion with a loop test.

Generic comparisons retain a value family, a branch family and a local branch
variant. Each vector dimension has one opcode with sub-operations for addition,
subtraction, multiplication, division, construction, component read and component
write. Component indices stay in `n3`. Cells use separate primary opcodes for
creation (`CELL_NEW`), reads (`CELL_GET`) and writes (`CELL_SET`). List and map
allocation share one opcode, as do generic inside and outside range tests.
Homogeneous numeric ranges retain their specialized runtime handlers.
`NOP_JMP_FOR` and `NOP_JMP_FOREACH` remain separate primary opcodes and keep their dedicated loop handlers. The old
map-only arithmetic opcodes are removed; scalar map accesses use the typed
load/store primitives instead.

An int/int comparison remains an exact signed 64-bit comparison. A mixed int/float
comparison converts the integer to binary64, matching the existing generic comparison
rule; integers above 2^53 can round before comparison. This is not a new exact
integer-versus-float comparison policy. Bool, string, reference and null comparisons
continue to use their existing generic instructions.

Negation inverts the comparison result rather than replacing an ordered comparison
with its apparent opposite. Thus `!(nan < x)` is true while `nan >= x` is false.
After `import math;`, use [`math.IsNaN`, `math.IsFinite` and `math.IsInfinity`](API.md#mathematics-and-vectors)
to classify a value explicitly. Each takes a `float` and returns a `bool`.
Ordinary supported `if` range conditions retain the inherited single range instruction.
Source-negated ordered range conditions remain two typed comparison branches so that
the NaN behavior of each original comparison is preserved.
Compound `while` conditions retain the inherited multi-instruction path; a single
numeric comparison in `while` uses a direct typed branch.

Numeric expressions and named scalar writes reach the bytecode emitter as `TypedIR` in `NeoCoreIR.h`.
Nodes retain the semantic operation, checked type ID, numeric storage type, literal
value or resolved symbol identity, ordered operand indices, and original source span.
Mixed arithmetic has explicit conversion nodes. A collision-free marker in the
statement skeleton identifies an IR root; it contains no numeric operand or operator
text. The emitter validates the graph and emits instructions directly from its nodes.
The compile descriptor borrows the IR only until compilation returns; compiled
programs and saved images do not retain pointers to the graph.

Operations that still use typed `LegacyExpression` leaves include calls with special
lowering, some container or host writes, and unmigrated selectors. Each leaf is
compiled when traversal reaches its original
evaluation position, with the current lexical scope and original source coordinates.
The synchronous fragment parser borrows its parent constant scope instead of copying
the entire table per leaf. The parent outlives the fragment; imports remain isolated,
and no borrowed compiler pointer survives into a program or bytecode image.
For example, `(1 / 0) + F()` must fail before `F()` executes. Earlier operands are
snapshotted before later effects, including assignments hidden inside an IR marker.
Logical short-circuiting remains in the existing statement/expression compiler.
Unary negation, bitwise negation, and logical inversion also have semantic IR nodes.
Numeric negation selects the `Neg` sub-operation of `NOP_I64_ARITH` or `NOP_F64_ARITH`; bitwise negation uses typed
integer XOR. `NOP_LOG_NOT` reads a checked bool payload in NeoCore, without dynamic
truthiness conversion.

Named `int`, `float`, `bool`, `string` and enum assignments have explicit storage targets
in IR. Numeric compound assignments and prefix/postfix increment/decrement use the
same path. For a plain assignment to any script struct field, the target records
the root variable or indexed list/map element and the ordered field path.
Scalar collection elements also use typed IR. Host properties and vector
components retain their existing write paths.

The RHS finishes before the target path is resolved or a compound assignment reads
the old target value. Explicit numeric widening precedes the operation. Assignment
and prefix results retain the stored value; postfix results retain the old value,
even when later operands modify the same storage. Typed arithmetic errors occur before
the write, preserving the destination while retaining already completed RHS effects.
Struct fields store values directly, without alias cells. Whole-struct assignment
replaces the destination with an independent copy. For a named Vector3, Vector4 or Quaternion with no closure capture,
a component update reads the current two slots after evaluating the right-hand
side, then writes back the replacement. A captured variable or a Vector2
component update retains the existing cell representation.

An assignment or increment that forms a whole statement does not use its result. The
checker marks that root node (`IRNode::discardResult`), and the emitter then stores
into a plain local, parameter or file variable directly: the arithmetic instruction's
destination is supplied before generating that final instruction, so neither a
result temporary slot nor a trailing `MOV` is needed,
and a variable on the right-hand side is read in place instead of being copied first.
`sum += i + bias;` therefore compiles to two typed instructions, `t = i;` to one `MOV`,
and a discarded postfix increment does not keep the old value. Assignments whose
result is consumed (`a = (b = 1)`, `(x = 1) + (x = 2)`, a returned or passed
assignment) retain their stored values independently of later writes. The destination
is not passed into inner assignments or operand calculations. Struct field paths and
captured cells retain their existing resolution and value-preservation paths.
Typed arithmetic handlers check and compute before they store, so a failing direct
write still leaves the variable unchanged. Transitional expression producers can
still use the existing guarded adjacent-instruction optimization when necessary.

A discarded assignment from a named script call writes directly to the variable
on normal return, without allocating a return temporary. Errors, suspension and
cancellation do not perform that write. Debug-info compilation retains the return
temporary and following assignment so return/assignment stepping remains unchanged.

Equality and inequality retain their checked operands in IR, including reference and null
comparisons. List literals retain ordered element nodes and their conversions. The emitter
fills a fresh list from left to right before assigning it to the destination, so element
expressions can still read the previous destination value.

Storage references carry a one-based index into the checked declaration table. The
backend binds ordinary variables and parameters to slots at declaration time and
restores the enclosing bindings at block exit. Anonymous functions resolve captures
through the parent frames. These compile-time indices do not enter the bytecode image.

The checked frontend lists named script functions and generated helpers in declaration
order. The backend reserves their IDs and parameter layouts before emitting any bodies,
so forward calls and recursion do not require a second token scan. Anonymous closures
receive IDs when their bodies are emitted. The frontend marks each compiler-generated
helper in the typed IR. The backend writes `FUNT_INTERNAL` in the existing one-byte
function kind field. Only `FUNT_EXPORT` entries carry a public function name.
Lambda factories are internal and user-written lambda bodies remain `FUNT_ANONYMOUS`.

Ordinary registered built-in calls and native host methods, property getters and globals
use their checked signatures and ordered operands directly. The image still refers to
the same registered link names. Calls with output parameters, custom lowering and
script-implemented host bindings retain their existing calling conventions.
The [console host](HeadlessHost.md) resolves a literal `Headless.Bind` path
to a member ID and checks the named function against its precomputed callback
type during compilation. The declaration adds no runtime event or path lookup.
A left-associated string concatenation chain is one ordered IR node. Operands
are evaluated once from left to right. A parenthesized right-hand chain evaluates
as a unit. For `s = s .. ...`, the compiler can assemble a computed suffix
separately and append it to the original value of `s` after evaluation.

Named script calls carry resolved function signatures and ordered argument nodes.
Arguments finish left to right before being moved to the shared call window.
Struct copy and the transfer of `null` into a reference-typed slot are explicit IR operations. Return records
carry their owner function, value and source location; the emitter verifies their
types and reuses the existing call/return instructions. Void fallthrough and
generated helper bodies still use the transitional statement compiler.

Scalar list, map, array and compact-array accesses retain the checked receiver,
key, value and evaluation order in IR. They emit typed load/store primitives;
eligible struct-list fields use checked row operations. Numeric elements of
list fields can use one operation for a read or a standalone assignment,
addition or subtraction. See [Typed storage](TypedStorage.md) for the matching
conditions and the load-time groups used by non-debug execution. A general scalar
fusion pass (`FUSED` roots with `EXTEND` slots executed outside the dispatch loop)
existed between image versions `0160` and `0162` and was removed in version
`0163`: paired measurements on 2026-11-08 showed that its execution plan cost
more per primitive than the dispatch it saved, so plain dispatch through the
load-time runtime opcodes was faster in every benchmark case. Instruction budgets
and timeouts are checked at every dispatch. In non-debug images a grouped dispatch
or an in-place loop test executes up to four image instructions between checks, so a
budget counts dispatches rather than image instructions; debug images are not
grouped, and debug stepping sees exactly the instructions in the image.

String concatenation writes directly into the final string buffer and retains
both input values until the result is complete. Null spelling, byte-length limits,
and UTF-8 character counts are unchanged. In non-debug compilation, an adjacent
`string(value)` that produces only a temporary for concatenation is performed by the
existing concatenation instruction, avoiding an intermediate VM string. Stored
conversion results, intervening instructions, control-flow joins, and debug-info
programs retain the separate conversion. Implicit scalar conversions in `..` use
the same path and add no opcode.

Arrays, vectors, and generated helpers retain private compile-only intrinsics in
the textual skeleton. Their metadata carries types and source lines, and each
intrinsic emits instructions without a runtime helper call frame. Declarations,
function layout, control flow, and these remaining paths have not yet moved to a
whole-program IR emitter.

Arrays and vectors have dedicated instructions, described in the same central
metadata header as the numeric instructions. Vector2/3/4 construction, arithmetic,
component reads and functional component replacement use known component layouts.
Quaternion construction uses its own instruction and takes components in wxyz order.
Array construction, reads and writes select bool, int64, binary64, int32, float32,
Vector2, Vector3, Vector4 or Quaternion at compile time. Array methods (`len`, `resize`,
`reserve`, `append`, ...) are built-in API calls, not instructions; internal
reference-cell allocation/reads/writes preserve owned values.
The handlers retain bounds, capacity, allocation and destination-reference cleanup,
but do not rediscover the input element type during each operation.

Array and vector writes are expanded into instruction sequences during compilation.
They evaluate the RHS, then capture the target and index once, read the old value
when required, calculate, and store. Component expressions return the float32 value
actually stored; postfix expressions preserve the old value. These operations do
not create script helper frames or invoke native library constructors. Three/four
input operations use a validated contiguous temporary-slot range. Each instruction
still occupies eight bytes; there are no extension slots or hidden resume states.

`const` initializers, `case` labels, struct field defaults and argument defaults share one frontend
constant evaluator over the checked expression tree. Constants are evaluated once
at declaration, including integer-to-float widening, and subsequent references use
that stored value. Lowering emits the evaluated literal rather than asking the
backend to recalculate the expression. Integer wraparound, division errors, shift
bounds, decoded strings and signed zero follow the same rules in these contexts.
Only a resolved vector/Quaternion constructor can be evaluated as a call; an
ordinary function returning a vector is not a constant constructor. Host/builtin calls,
lists/maps, whole-struct helpers and host property
write composition retain their existing paths. Host vector calculations use the
new instructions inside the write helper, while getter/setter calls independently
revalidate the saved receiver ID. Bool/string conversions remain checked generic
conversions. Numeric expressions now emit from structured IR; the remaining
compile-only intrinsics and compatibility leaves are explicit migration boundaries,
not a complete typed-AST-to-bytecode backend replacement.
The compiler and loader use backend image version `0189` only. Each backend image
includes the fixed list, record, map, array and set layouts needed for standalone execution.
The outer container accepts only version 7. Recompile images from earlier
versions even when their backend bytecode matches. Ordinary images keep the
source file list and module names. Debug images also keep variable symbols,
scope names, helper mappings and file-relative lines. Lines 1 through 65,534
are representable in each source file. Later code compiles with a warning
and reports its file with an unknown line.

The image stores original positions for lambda bodies and host writes as
32-bit indices into the combined source line table. The writer and reader
check each nonzero index against that table, counting from 1. Zero marks a
shared helper whose errors use the caller's location. The 16-bit limit on
debug line numbers applies within each source file.

Enum type entries store member names and signed 64-bit codes. The five
generic `NOP_TABLE_*` arithmetic-write instructions, their handlers and
unused table-update helpers have been removed. Compound writes to collection elements
emit a read, arithmetic operation and ordinary write. Vector component writes use the typed vector operation and store the updated
vector back into its owner. Vector compound RHS values round to float32 on storage, not before arithmetic.
Out-of-range compound writes fail at the initial read and report a read-index
error; the destination remains unchanged.
The unused `NOP_AND3`, `NOP_OR3`, and `NOP_VERIFY_TYPE` instructions were also removed; active bitwise operators and range-loop conversions
retain their existing behavior. Earlier images are rejected because opcode numbers
changed.

Generic three-operand arithmetic and bitwise instructions (`NOP_ADD3`, its local
variant, and the corresponding subtraction, multiplication, division, remainder,
shift, XOR, AND, and OR forms), generic compound arithmetic (`NOP_ADD2` through
`NOP_XOR2`), `NOP_MOV_MINUS` and its local variant, and fused
`NOP_READ_ADD`/`SUB`/`MUL`/`DIV` are excluded from the NeoCore opcode set and VM
dispatch. The frontend always emits the checked typed path; its generic lowering
mode has been removed. Literal folding uses compiler semantic operations rather
than generic VM opcode numbers. Comparisons still needed for bool, string, and
reference values, and other unmigrated operations, remain available.

CMake links `NeoCore::Runtime` to `neocore_backend`. Dynamic NeoScript library
targets and their separate test distribution have been removed from this checkout.
The shared VM code required by typed execution remains; the generic arithmetic,
logical, increment and runtime type-query opcodes of the dynamic language have been
deleted from the source rather than compiled out.

The current frontend covers scalars, vectors, enums, nominal structs and their fields,
typed arrays, homogeneous lists/maps/sets, nested collections, named functions,
function values and closures, forward and recursive calls, block scopes, conditions,
range loops, `foreach`, returns, and checked library calls. String, regex, UTC time,
TimeSpan, Stopwatch, HTTP requests, and script coroutines have explicit signatures.

Built-in APIs use one signature model. `NeoCoreApiTable.inc` declares each API once
(`NEOCORE_API(owner, "result name(params)", flags, body, description)`). Type variables `Self`,
`T`, `K` and `V` are filled from the receiver type. The checker resolves a method by
receiver type and name, or a module function by `module.name`, and reports
argument-count, type and `out` errors from the declaration. Host bindings are
checked by the same routine from their `HostBinding` signature. A checked call is
lowered to an API call notation; the image stores the link name (`map.contains`)
and the loader binds it to the body index (`NATIVECALL` for functions, `APICALL` for
methods, whose receiver stays in the caller's slot). There is no run-time lookup
by method name and no per-type library hash table; an image that names an API the
runtime does not have is rejected at load. Methods and functions have no dedicated
opcodes: `len`, `contains`, set operations, array `append`/`resize`/`reserve` and the
math functions are all API calls. Element access, component access, arithmetic and
constructors remain instructions.

The `ApiNoSynchronousReentry` flag marks built-ins that the VM rejects during
a synchronous native-to-script call. The compiler checks this flag on the
resolved declaration when validating [synchronous host implementations](HeadlessHost.md#synchronous-implementations).
For example, a mapped function can call `AsyncRequest.close` but cannot call
`coroutine.close`. The check follows named helpers and mapped members.

Script modules are resolved and combined before static checking; they do not enter
the inherited dynamic compiler directly.
Explicit host schemas additionally expose nominal native objects, host globals,
methods, and read/write properties with scalar, vector, native, struct, collection
and function signatures. Members and
argument types are resolved before backend compilation; see [HostBindings.md](HostBindings.md).
Host event schemas additionally associate a registration member and literal event
name with an exact function type. `GameObject.AddEvent("OnUpdate", OnUpdate)`
therefore checks `OnUpdate` against the host's declared signature without requiring
`export`. Different event names may use different callback signatures; this is
compile-time event selection, not general method overloading. Unknown names,
nonliteral names (including `const` identifiers), and mismatched callbacks fail
compilation. The existing host-call instruction invokes the selected binding.
The host retains the callback value and caller instance ID, resolves its receiver
object ID at runtime, and owns dispatch, suspension scheduling and registration
cleanup on reset or destruction.
Host object values may be null: an unbound global, a host result such as a failed
lookup, or a variable that was never assigned. The compiler does not track null
guards. Compare with `null` wherever it is useful; a member access or method call on a
null host object fails at runtime with "cannot access ... on a null host object",
in the same class as access to a destroyed object.

`array32<int>` and `array32<float>` retain compact int32/float32 element storage
while reads produce the ordinary int64/binary64 scalar types. Their constructors,
reads and writes select dedicated instructions; `append` is a built-in API call. Integer stores
reject out-of-range values before mutation; float stores use the common float32
rounding rule. Assignment/prefix results are the stored value and postfix results
are the old value. `int32` and `float32` remain unavailable as scalar declarations.

The owning host value API supports typed aggregates and retained function values.
Closures retain their creating instance identity; reset or cross-instance invocation
is rejected. Script JSON uses `system.jsonEncode(value, sortKeys)` and
`system.jsonDecode<T>(text)` with a compile-time target type. Host decoding uses
an explicit registered target type. The
[typed C ABI and Unity package](../Unity/NeoCore/README.md) expose these contracts
without dynamic fallback. The CLI's `--lsp` and `--dap` modes use the NeoCore
frontend and source maps. Dynamic NeoScript integrations remain in the original repository.

The runtime compiler indexes declarations and brace positions before reading
function bodies one statement at a time. A preliminary pass resolves default
arguments and host bindings when needed. It checks only bodies that might
require shared storage for Vector2 writes or captured wide vectors. A possible
reference to a previously declared Vector2 global also qualifies.

If the preliminary pass reports errors and skipped bodies, a diagnostic pass
checks the source one statement at a time without emitting code, up to the
configured diagnostic limit. When an error in a function signature, condition,
loop header or `switch` label keeps the compiler out of a body, that body still
gets a syntax check. The language server uses the full-tree parser for diagnostics.

When diagnostics reach the limit, both paths give syntax errors priority
over type errors and display the selected diagnostics in source order.
The runtime checks syntax again one statement at a time only when the
limit is reached. If a malformed switch label interrupts parsing, earlier
clause bodies still receive syntax checks.

For named functions and lambdas, the compiler skips the missing-return
diagnostic if the parser recovered a broken statement in the body or the
checker reported an error while checking it. A diagnostic in an earlier
function does not disable return checks in later functions.

Frontend diagnostics identify the original source line and column in every mode.
The CLI omits debug metadata by default; use `neocore --debug --file source.nc` for
runtime source-line information. The compiler tracks the original positions of
operators and statements through lowering. Nesting and jump limit diagnostics
use those positions even when the generated code has different columns.
Timed benchmarks run without `--debug`.
The inherited raw bytecode `LoadProgram` API does not restore the source filename
registry; saved debug images retain instruction lines and function frames, while
source compilation also supplies filenames. The dedicated op path preserves this boundary.

## Declarations and functions

Every variable, parameter, and function return type is explicit. There is no `var`
declaration, no `fun` declaration keyword, and no inferred function return type.
Whitespace after the closing `>` of a collection type is optional. For example,
`list<int>items` and `list<int> items` declare the same variable. This also applies to function parameters.
The compiler reserves `fn` for function types and lambdas and `set` for set types
and constructors. Both names are valid struct fields, so `x.fn` and `x.set`
can be read and written. Using either name for a variable, parameter, loop
variable, function or struct produces a diagnostic at the declaration.
The names `any` and `enum` are also reserved.

`is`, `as` and `out` are reserved in entry files and imported modules. Use
`is` for a native type test, `as` for a native cast or an import alias, and
`out` before an output argument. None can name a variable, parameter, function,
type, field, enum member, module or alias. Compile definitions, predefined enums
and host identifiers follow the same rule. Only exact lowercase spellings are
reserved. For example, `isReady`, `alias` and `output` remain valid.

A struct cannot be named `coroutine`
because it introduces a coroutine type. A variable or function can be declared
with it when the `coroutine` module is not imported, and the name can then be
read, assigned and called. With a variable named `coroutine` in scope,
`coroutine.x` accesses that variable's member. Without a matching declaration,
access to the module requires `import coroutine;`.

```cpp
int count = 0;
float speed = 1.5;
bool enabled = true;
string label = "player";

int Fib(int n)
{
    if (n < 2)
        return n;
    return Fib(n - 1) + Fib(n - 2);
}

void Reset()
{
    count = 0;
}

print(Fib(12));
```

Function signatures are collected before bodies are checked. A function may call
a later function or itself, including mutual recursion. Variables must still be
declared before use; this also applies to a function's access to file variables.
There is no function overloading in the initial language. Function prototypes are
not a substitute for a body.

Named functions may declare trailing default arguments:

```cpp
const int DEFAULT_COUNT = 3;
int Add(int a, int b = DEFAULT_COUNT) { return a + b; }
void Move(Vector3 offset = Vector3(0, 0, 0), bool local = false) { }
int answer = Add(4); // compiled as Add(4, 3)
```

Defaults are checked at the declaration, using the same constant evaluator as
`const` and field defaults. Earlier constants, scalar literals, enum members,
constant enum conversions, nullable `null` and constant Vector2/3/4 or Quaternion
constructors are supported. The compiler rejects variables, parameter references,
ordinary function calls, struct or collection construction and non-finite constants.
Existing nullability and numeric widening rules apply. Required parameters cannot
follow defaults. Named arguments and skipping a middle argument are unsupported.

The compiler fills omitted arguments at each resolved named call, including calls
to later declarations, recursive calls and imported functions. Supplied arguments
keep their evaluation order. The function body receives its full declared arity;
there is no runtime default selection or new opcode. Defaults are not part of a
function-value type: indirect calls, coroutine entry invocation and host-to-script
calls still require every argument. Lambdas/function types cannot declare defaults.

Registered API defaults use the same compile-time insertion rule. Built-in
signatures spell them as `bool ignoreCase = false`; host methods use
`HostSchema::SetMethodDefaults`. `out` parameters cannot have defaults. Legacy
`?` API parameters whose omission has distinct behavior, such as append-at-end,
retain that behavior instead of receiving an invented constant. Changing a default
requires recompiling callers. Host image contracts include registered defaults.

Top-level calls also require every file variable accessed by the called function
to have completed initialization at the call site. The compiler follows transitive
calls, including recursive cycles, and treats both reads and writes as accesses.
This analysis is conservative: an access inside a branch still counts even when
a particular run would not take that branch. For example, `int first = ReadLater();`
before `int later = 1;` is rejected when the later definition of `ReadLater` reads
`later`. Moving the call after `later` is initialized makes that ordering valid.

A `void` function can use `return;` or reach its closing brace. It cannot return a
value, and a void call cannot be used as a value. A non-void function must return a
compatible value on every path that can reach the end. Return analysis is
conservative: an unproven path is not treated as returning.

File declarations retain the separate visibility roles: `public` exposes a symbol
to script modules; `export` exposes it to the host. One does not imply the other.
Host access and module access must eventually check the declared signatures at
their boundaries, not merely rely on the source declaration.

`const`, `public`, and `export` declarations are file-scoped. A constant needs an
initializer. Scalar literals, earlier constants, enum members, constant enum
conversions, numeric arithmetic and integer bit operations are supported. Logical
operators (including `!`), comparisons and string concatenation in constant
initializers remain unsupported. Nonfinite constant
results, division by zero, integer division overflow and shift counts outside
`[0,63]` are compile errors at the original expression. The same logical and string
operators remain available in ordinary
runtime expressions. `export const` is rejected; use `public const` for a module constant.

## Value parameters

NeoCore does not support pointers or `T&` local declarations, parameters or returns.
Functions return changed scalar, vector or struct values, which callers assign explicitly.
Structs and vectors have value semantics. Collections retain shared-container semantics,
and native objects remain validated IDs; removing language references does not change
these identity or lifetime rules.

A registered API parameter may be declared `out`. This is not a reference: the call
copies the argument variable into the call window, the API body may overwrite that
slot, and the value is assigned back to the variable after the call (structs are
cloned on the way back). A body that does not write the slot leaves the variable
unchanged. Only API signatures can declare `out`; user-defined functions, function
types and lambdas reject it at compile time, and the argument must be a plain
writable variable of exactly the parameter type. See [API.md](API.md).

## Scalar types and conversions

| Type | Meaning | Default without initializer |
| --- | --- | --- |
| `int` | Signed 64-bit integer | `0` |
| [Enum](#enums) | Distinct type with a signed 64-bit code | The member with code `0` |
| `float` | IEEE binary64 floating-point value | `0.0` |
| `bool` | Boolean | `false` |
| `string` | String reference; may be null | `null` |
| `void` | No returned value | Not a variable or parameter type |

Nullability is a property of the type category rather than a per-declaration marker.
`int`, `float`, `bool`, enums, `Vector2/3/4`, `Quaternion` and structs can never hold null.
Assigning `null` to them or comparing them with `null` is a compile error.
Strings, lists, arrays, maps, sets, function values, coroutines and host objects can
always hold null, default to null when declared without an initializer, and may be
compared with `null`. The `T?` spelling is rejected with a message that names the
rule. Using a null reference (`s.len()`, `items[0]`, `f()`, `go.Position`) is a
runtime error, not a compile-time proof obligation.

The compiler reads [numeric literals](ScriptAuthoring.md#numeric-literals)
with a decimal point (`.`) in every host locale. It checks each decimal float
literal before lowering. The compiler, text loader and runtime use the same
[decimal conversion](../NeoSource/NeoNumberFormat.cpp) for literals,
`Float` definitions and numeric text. They round directly to the nearest
binary64 value with ties to even, using the reader shared with JSON. A result that rounds to infinity is a compile error
at the literal, including in ordinary expressions, constants and defaults.
Subnormal values and rounding to zero are allowed. This check applies to the
literal itself. The rules for [constant expressions](#declarations-and-functions)
and runtime arithmetic still apply to operations on those values.

The compiler may infer the type of an intermediate expression, but never changes
the declared type of a variable after an assignment. Assigning an integer to a
float inserts a numeric conversion, including at argument and return boundaries.
Float-to-int conversion is explicit. Integer-to-float conversion can lose precision
for integer magnitudes above 2^53. A bool is not a numeric value or an integer alias.
Conditions must have type `bool`; numeric and string truthiness are not supported.

The frontend checks `print` and explicit scalar conversions. Each conversion
takes one argument. `int(value)` and `float(value)` accept numbers, bools and
strings. `int(value)` also accepts enums. `string(value)` accepts all of these
and formats `null` as `"null"`. Use `int(value)` to convert a float to an integer.
`print`, `string(value)` and `..` format floats with up to six significant digits
and a decimal point (`.`). After rounding, decimal exponents outside -4 through 5
use scientific notation. `math.tostr` uses up to 17 significant digits for
serialization. These [formats](API.md#mathematics-and-vectors) round to nearest
with ties to even, independently of the host locale and thread rounding mode.

A string argument must be a complete decimal number: `int(text)` takes a signed
integer in the 64-bit range and `float(text)` a finite decimal with an optional
fraction and exponent. Any other text, including surrounding whitespace, a
numeric prefix followed by other characters, hexadecimal, `inf`, `nan` and a null
string, is a runtime error. `system.intOr(text, fallback)` and
`system.floatOr(text, fallback)` return the fallback instead.
The [API reference](API.md#language-intrinsics) lists the removed spellings
and their replacements.

`math`, `system`, and `coroutine` are built-in imports. Numeric math calls currently
include `sin`, `cos`, `sqrt`, `abs`, `floor`, `ceil`, and `pow`; integer arguments
widen to float. The built-in API table (`NeoCoreApiTable.inc`) lists every supported
signature, and the checker reports argument-count, type and `out` errors from it.
Other backend library functions and host members absent from the supplied schema
are rejected rather than delegated to unchecked dynamic resolution.

Integer arithmetic retains the backend's 64-bit wrapping rules for addition,
subtraction, multiplication, and negation. Integer division and remainder reject
zero divisors and the minimum-integer divided by minus-one case. `%` is integer-only.
Shifts require an integer count in `0..63`. Floating-point arithmetic retains signed
zero, NaN, and infinity. Runtime failures remain failures rather than becoming
unchecked native operations simply because source types are known.

## Enums

Each file-level `enum` declares a distinct, non-nullable value type.

```nc
const int BASE = 10;
public enum State { Failed = -1, Idle, Ready = BASE, Running, };
const State Start = State.Idle;
struct Task { State state = State.Ready; };
State Choose(bool active, State fallback = State.Idle)
{
    return active ? State.Running : fallback;
}
```

The first member defaults to zero. Each subsequent member without an initializer
uses the preceding code plus one. Here the codes are -1, 0, 10 and 11. An explicit
initializer must be an `int` constant expression and can use earlier constants.
The enum's members become available after its declaration. An enum name
cannot be a built-in module name (`math`, `system`, `coroutine` or `jobs`).
A trailing comma is optional. The closing semicolon is required. Empty enums,
duplicate names or codes, automatic increment past the signed 64-bit maximum
and declarations without a member at zero are compile errors. The zero member
is the default for variables, fields and array elements without an explicit fill.

Use `State.Ready` or, after an import, `alias.State.Ready`. Members have the
declared enum type. Assignment, equality (`==`, `!=`), conditional branches and
`case` labels require matching types. The same rule applies to arguments, return
values and callback signatures. Enums have no implicit numeric or boolean
conversion, ordering, arithmetic, increment, decrement or bitwise flag operators.

`State(code)` accepts an `int` and `int(state)` recovers its signed 64-bit code.
Both conversions preserve all bits, including codes with no declared name.
For example, `int(State(999))` is `999`. Neither conversion checks membership.
The VM reuses integer storage and operations while the compiler keeps each enum
distinct. Use `int(state)` for an array index or to pass the code to an integer
API. A float or another enum requires an explicit intermediate `int` conversion.

`string(State.Ready)`, `print(State.Ready)` and string concatenation use the
member name `Ready`. An unnamed value such as `State(999)` displays as `999`.
The debugger displays `State.Ready (10)` or `State(999)` respectively.
[JSON](JSON.md#enum-values-and-map-keys) always uses the numeric code.

## Control flow

Conditional expressions use `condition ? whenTrue : whenFalse`. The condition is
strictly `bool`, including a comparison such as `a == b`; all other condition
types are compile errors. The condition is evaluated once, followed by exactly
one result expression. Both result expressions are statically checked even when
the condition is a literal.

Matching value types are accepted, including vectors, structs, collections,
function values and host objects. Mixing `int` and `float` produces `float`.
If one host object type derives from the other, the result has the base type.
A `null` branch preserves the other branch's type only if it allows null.
For example, `(ready ? name : null)` has type `string` when `name` is a string.
The selected value can still be null. Check it before calling a method.

Both branches must produce values. The compiler rejects `void` branches and
does not widen collection elements or create a dynamic union type. The result
is not an lvalue. Existing struct/vector copy and collection identity rules
still apply when storing or passing the result.
Typed list and map literals in branches receive the surrounding declaration,
argument or return context under the existing literal rules.

The operator binds less tightly than logical OR and more tightly than assignment,
and associates to the right. The middle expression may contain an assignment;
parenthesize an assignment in the final expression. For example:

```nc
string key = enabled ? "b" : "a";
k = (a == b ? a : b) == d ? e : f;
int chosen = first ? 1 : second ? 2 : 3;
```

Constant conditional expressions follow the current constant-expression rules:
the condition and both result expressions must be constant-compatible, and the
shared evaluator computes only the selected branch. Existing restrictions on
logical/comparison expressions and calls in constant contexts still apply.
Thus `true ? 7 : 1 / 0` can be a constant, but an unknown name or incompatible
branch type remains a compile error even when unselected.

The frontend records one `Conditional` IR node with a bool condition and two
explicitly converted values. The backend uses existing conditional jumps and
moves into one temporary result slot. It preserves control-flow joins so return,
producer-retargeting and adjacent-instruction optimizations cannot rewrite a
branch-only instruction as if it executed on every path. No new VM opcode or
image format is required; debug positions, errors and suspension retain the
selected branch's normal execution path.

Control-flow forms are blocks, `if`/`else`, `switch`, `while`, range `for`, `foreach`,
`break`, `continue`, `return`, and `yield`. Range iteration uses an explicit integer declaration:

```cpp
int total = 0;
for (int i in 0, 10)
    total += i;
print(total);
```

Both bounds must be `int` expressions. The loop evaluates the start and end
once, in that order. It visits the start and increments by one while the
current value is less than the end. Equal or descending bounds give zero
iterations. A third expression, even `1`, is a compile error.
`continue` advances the counter once and `break` exits the loop.

The `for` variable is a read-only `int` in the body. Its value is known at
runtime and can be captured by a lambda. The compiler rejects assignment,
compound assignment, `++`, `--` and `out` on the counter, including inside
lambdas. Copy it to a local variable to modify the value independently.

Ordinary expression operands and call arguments retain left-to-right
evaluation. Scalar assignments and plain assignments (`=`) to any
script struct field finish the right-hand side before resolving the target.
This applies to nested fields and to structs stored in lists and maps.
Direct indexed writes evaluate the
collection and then its index exactly once after the RHS, for lists, maps, ordinary
arrays and compact arrays alike. This replaces the inherited left-target-first
order of plain list/map assignment.
Type checks and conversions must not reorder side effects.

`switch` keeps the inherited table-dispatch form: the VM evaluates the selector
once and jumps through a per-switch table, so matching does not grow into a
comparison chain. The selector must be `int`, `string` or an enum. `float` is rejected
because exact comparison is unreliable, `bool` is rejected because `if` already
expresses a two-way choice, and a null `string` selector falls to `default`. The
selector type is known at compile time, so each `case` must list compile-time
constants of exactly that type, including `const` names and constant arithmetic.
A label that evaluates to `null` is a compile error, including a named constant
or a conditional expression whose selected arm is null. An empty string is a valid
label. A label of another type, a duplicate value, and a second `default` are
compile errors.

For a `State` selector, `case State.Ready:` and `case State(999):` are valid.
For an `int` selector, use `case int(State.Ready):`. The compiler does not require
exhaustive matching. Include `default` to handle unnamed codes even when every
declared member has a case.

```cpp
const int Idle = 0;
const int Moving = 1;

string Describe(int state, string tag)
{
    switch (state)
    {
    case Idle:
        return "idle";
    case Moving, 2:
        if (tag == "fast")
            break;
        return "moving";
    default:
        return "unknown";
    }
    return "fast";
}
```

There is no fallthrough: a clause ends at the next `case`, `default`, or `}` and
continues after the switch. Combine labels with commas instead of stacking empty
clauses; a clause without a body is rejected so that C-style fallthrough intent
cannot be silently lost. `break` leaves the switch, `continue` applies to the enclosing
loop, and each clause body is its own block scope. A switch returns on every path
only when it has a `default` and every clause returns. The clause order does not
affect matching, and an unmatched value runs `default` or skips the switch.

## Nesting and chain limits

The compiler bounds its recursion by counting levels, not by measuring the
stack. A source is therefore accepted or rejected at the same point in every
build configuration, and a source over a limit ends with a diagnostic.

| Limit | Value | Diagnostic |
| --- | --- | --- |
| Parser recursion | 136 units | `source nesting exceeds compiler limit` |
| Expression tree height | 256 | `expression chain exceeds compiler limit` |
| `else if` branches after one `if` | 256 | `else-if chain exceeds compiler limit` |
| Statement tree height | 384 | `source nesting exceeds compiler limit` |
| Lowering recursion | 256 units | `expression chain exceeds compiler limit` |
| Combined statement and expression depth | 128 levels | `combined statement and expression nesting exceeds the compiler limit of 128 levels` |
| Typed expression height | 128 levels | `expression nesting exceeds the compiler limit of 128 levels` |
| Struct field path | 128 fields | `field access exceeds 128 levels` |

A parser unit is one active statement, type, expression or unary parse. One
level of parentheses, call arguments, an index or a list literal costs two
units, an operator operand inside that level costs one more, and a braced
statement costs two. The lowering budget is shared by typed IR construction
(one unit per level) and backend text rendering (two units per level); vector
operations and constructor calls alternate between the two.

Measured on a top-level statement, the limits accept:

| Shape | Accepted |
| --- | --- |
| Nested calls `F(F(...))`, parentheses, indexes `l[l[...]]`, method arguments | 65 levels |
| Nested levels that also hold an operator, such as `(a + (a + ...))` or `F(-F(...))` | 43 levels |
| Nested lambdas | 33 levels |
| Nested braced `if` or `while` statements | 62 levels |
| Nested blocks | 124 levels |
| `&&` or `\|\|` chain of comparisons | 255 terms |
| `..` chain | 256 terms |
| `else if` chain | 256 branches |
| `+`, `-`, `*` or `\|` chain of integers | 126 terms |
| Method call chain `t.trim().trim()...` | 124 calls |
| Right-nested conditional chain `c ? x : c ? y : ...` | 124 arms |
| `Vector3` chain `v + v + ...` | 43 terms |
| Nested `Vector3` sums `(v + (v + ...))` | 42 levels |

Shapes share the budgets when combined: 33 nested `if` statements leave room
for 33 nested calls inside them. `&&`, `||`, `..` and `else if` chains are
processed iteratively and do not use the nesting budget. Other operator chains
recurse in the backend and stop at its limit of 128 levels. Generated code
that needs a longer expression should split it into typed locals.

The limits are sized for unoptimized builds on a 1 MiB thread stack, the
Windows default. The [nesting regression](../Tests/neocore_nesting_limits.cpp)
compiles the boundary cases on an 896 KiB thread on Windows. A host that
compiles scripts on its own thread should give that thread at least 1 MiB.

## Slot and call limits

A function has up to 32,767 logical slots including its result, parameters,
locals and live temporaries. Its frame and largest outgoing call window
together can use up to 32,768 physical cells. Two-cell values consume both
cells. The compiler checks these counts after it compacts the frame.
File-scope statements form one function.

Slots are reused across statements and blocks.

- A temporary is free when its statement ends. A later temporary of the same
  storage type takes it, and so does a window of call or constructor operands
  with the same types.
- A local is free when its block closes. A later declaration of the same type
  takes it. `int` and an enum are different types here, and a struct, list, map
  or function local shares a slot only with the same declared type. A `for` or
  `foreach` loop takes the slot group of an earlier loop whose variables and
  source have the same types.
- Hidden slots for closure captures and hoisted loop constants belong to the
  whole function.

A slot keeps one type for the whole function, so a function needs one slot for
each type that is alive at the same point, however many statements it has.
Declarations at the top level of a function body are alive to its end and each
keep a slot.

A few temporaries are created where the compiler cannot state their type, and
each takes a new slot:

- a lambda value (`h = fn(int a)->int { ... };`);
- the cell of a Vector2 or a captured vector local with a component assignment
  (`{ Vector2 q = v; q.x = 1.0; }`), one for each such declaration;
- the unused result of a call through a function value that returns nothing
  (`g();`).

These temporaries consume the same frame budget as ordinary slots.

`null` takes no slot of its own where a variable or a call argument receives
it: the compiler clears the receiving slot directly. Where an instruction needs
a value operand (a comparison, an element or field store, a `return`), the
`null` temporary has the type of the value it is compared with or stored into
and is reused like any other temporary.

A function can reference 65,536 distinct call preparation plans. Each plan
describes the result and argument storage kinds and which arguments carry
output values. Calls with the same layout share a plan. Direct calls that
need no preparation instruction consume no entry in this table. A host
method can declare output values in the first 31 parameter positions because
the receiver occupies the first bit of its 32-bit output mask.

## Current host-call boundary

`NeoCore::Instance::Call(name, arguments)` invokes exported functions and validates
arguments before executing the instance. The function-value overload invokes a
retained callback without requiring export. Compile once with `Runtime::Compile`
(or isolated `Program::Compile`), then create
independent execution states with `Program::CreateInstance(error)`. Each instance
owns its script globals, host-global IDs, and pending invocation while retaining
the shared code. `Program::Call` and the other convenience methods delegate to one
default instance. Instances sharing a program execute serially on the host thread.
Reference-typed parameters and results accept null; value types reject it.
`CreateInstance` and `Reset` initialize every script global in one uninterrupted
step before returning success. Execution limits never split this step.
A successfully evaluated constant declaration uses the same evaluator as `const`.
Other declarations receive their type default, including struct field defaults,
zero vectors, identity quaternions and null references. A dynamic initializer
still runs at the declaration in source order. Arithmetic errors in ordinary
initializers remain runtime errors. Only the variable declaration participates
in preparation. Later assignments always execute with the surrounding code.

`ReadGlobal` and `WriteGlobal` access exported variables without starting the
script. `Run` or the first `Call` executes the top-level code at most once per
reset. `Run(limits)` can suspend this code inside a dynamic initializer, a
statement or a script function it calls. `Call` limits only the requested
function, so use `Run(limits)` first to bound the top-level work. Host reentry
is rejected during top-level execution. Failure is retained for subsequent
`Run`/`Call` requests. See [host examples](Embedding.md#setting-globals-before-the-first-run)
and [suspension rules](Embedding.md#suspension-and-lifetime).

The VM grows each [execution stack](TypedStorage.md#execution-stack-growth)
on demand. The default limit is 51,200 eight-byte slots across active frames
and their call windows. The compiler's per-function layout limits still apply.

An instance can suspend through `sleep(int)` or `AsyncRequest.wait()` and
resume through `Resume(deltaTime)`.
`Result::status` distinguishes `Completed`, `Suspended`, and `Failed`; successful
suspension still has `ok() == true`. Check `suspended()` or `IsSuspended()` and let
the host drive subsequent frames. `sleep(0)` yields once. Positive sleep uses real
elapsed time in integer milliseconds; negative durations clamp to zero and
durations above `INT32_MAX` milliseconds fail at runtime. The finite, nonnegative
`deltaTime` parameter is currently reserved and does not advance its timer. A busy
instance rejects another call without replacing its pending execution; the host owns event queuing. If top-level
code suspends during `Call`, the original function and argument values
are retained. `Resume` finishes that code and then executes that retained call
without a retry. Callback reentry remains synchronous and targets the calling instance.

The owning boundary marshals declared structs, collections, native IDs and function
values as well as scalars and vectors. Runtime-owned values retain their source
program and cannot cross into another program, even within a shared runtime.
Closures, coroutines and HTTP requests belong to their creating instance and
expire on reset. The host boundary checks for them inside collections, structs
and closure captures. Because shared collections can change after this check,
the VM checks the owner again before operating on a coroutine or request.
Unsupported boundary kinds fail explicitly before the requested execution starts.

The separate script-to-host direction uses `HostSchema` and `HostBindings` from
`NeoCoreHost.h`. `Program::Compile(source, bindings, error, ...)` copies the binding
configuration, checks the source against its schema, and links each member to a
fixed callback. It supports `int`, `float`, `bool`, `string`, declared native object
types, vectors/quaternions, structs, collections and `void` results. Registered
trailing defaults are supplied by the compiler; overloads remain unsupported.
See [the host binding contract](HostBindings.md) for setup, object ownership,
callback failures, and reentry rules.

Native types have nominal identity and reference semantics. A native variable
declared without an initializer is null. A native type and a host
global may have the same name; their expression/declaration contexts distinguish
them. Scripts cannot construct native objects, convert their handles to numbers
or strings, or print their internal representation. Equality compares compatible
native handles; unrelated native types are incompatible.

A host can register a single native parent with `AddObject("Gem", item)`.
Register the parent first. Call `HostSchema::Prepare` once after registration
to validate member conflicts and share inherited method, property and event
lookups across programs. Runtime linking also prepares unprepared schemas.
The resolver must accept a live derived object when a base is requested.
Use `TypeRegistry::IsNativeSubtype(actual, requested)` to check that relation.
Schema JSON version 5 records the native parent in `element` (zero for a root).
The reader still accepts versions 1 through 4.

An implicit upcast preserves object identity in assignments, arguments and
returns. Mutable collections and callback signatures remain invariant. For
related native types, `value is Gem` checks the live handle and `value as Gem`
returns that same handle on success. A missing, expired or incompatible handle
gives `false` or `null` respectively. Check the result before using members.
The compiler looks up `this` like any other identifier. If the schema declares
`Entity this` and only `Gem` provides `Value`, both reading `this.Value` and
assigning to it are compile errors. Use `Gem gem = this as Gem;` and check
`gem != null` before accessing `gem.Value`. Neither `is` nor a host binding
changes the static type of `this`. The name `target` is an ordinary identifier.

Host globals are read-only handle bindings in script code. Their writable
properties can still be changed. `Instance::SetHostObject` replaces a global ID
in that instance; existing script variables holding an older ID keep that value.
Set instance-specific IDs before `Run` when global initializers use those objects.
`Program::SetHostObject` changes only the default instance.
For an exported function with a native parameter, C++ can supply a typed
handle such as `Scalar::Object("GameObject", id)` to `Instance::Call`.
The [C++ boundary](HostBindings.md#passing-native-handles-from-c) accepts
the declared native type or a registered descendant, including through
multiple levels of inheritance. The same rule applies to individual object
values assigned to exported globals, list elements, map values and struct
fields. The declared type of a collection or callback must still match.
See the [mini game](../Samples/neocore/minigame/main.cpp) for a base-class
argument passed to `IsMover` and `MoverId`.

Property reads call the registered getter. Assignments evaluate the right-hand
side before the complete target object path; compound assignments then call the
getter, compute the result, and call the setter. The receiver is evaluated once.
Pre/post-increments preserve their respective result values. Read-only and
write-only restrictions are compile errors.

For a [struct-valued host property](HostBindings.md#struct-valued-properties),
`root.stats.hp = 60;` reads the struct once, changes the field and writes the
whole value back through the setter. This rule includes nested fields and
vector components. Assigning a new list to a field uses the setter, while
assigning an element of an existing shared list only changes the list.

Native values can be null, can be stored and passed to host parameters as null, and
can be compared with null. The host adapter rejects a null receiver before the
callback runs and passes null arguments through to the host callback, which decides
whether null is acceptable. Object liveness is still validated by the runtime
resolver on every host call.

Host argument readers are selected from the schema. Host result validation,
null-receiver checks and lifetime resolution remain runtime work. With debug
metadata enabled, generated property-helper locations map to the original
property operation. The [runtime error snapshot](RuntimeDiagnostics.md#runtime-errors)
omits all internal helper frames, including those with a mapped source line,
with or without debug metadata.

## Struct values

Structs are file-scoped nominal value types. Fields have explicit types and keep
their declaration order:

```cpp
struct Position
{
    float x;
    float y;
};

struct Particle
{
    Position position;
    int age;
};

Particle Advance(Particle particle, float dt)
{
    particle.position.x += dt;
    particle.age += 1;
    return particle;
}

Particle particle = Particle(Position(1.0, 2.0), 0);
Particle snapshot = particle;
particle = Particle(Position(10.0, 20.0), 3);
particle.position.x = 12.0;
particle = Advance(particle, 0.5);
```

The final `particle.position.x` is `12.5`; `snapshot.position.x` is still `1.0`.
The [complete sample](../Samples/neocore/scripts/structs.nc) prints
`12.5`, `1`, `21`, and `4` on separate lines.

`Position(x, y)` is a positional constructor with one argument per field. Ordinary
numeric conversion rules apply to each field. `Position()` and `Position p;` use
recursive defaults including numeric zero, the zero enum member, `false`, zero
vectors, the identity quaternion, null for string, collection, function and
host-object fields, or a nested struct whose fields have defaults. The positional
constructor still requires one argument per field even with declared defaults.

A field of type `int`, `float`, `bool`, `string`, enum, `Vector2/3/4` or `Quaternion`
may declare its own default, such as `int target = -1;`, `State state = State.Ready;`
or `Vector3 spawn = Vector3(0, 1, 0);`. The initializer must be a compile-time
constant. Supported forms include literals, `const` names, enum members, constant
enum conversions, signs, constant arithmetic and constant vector constructors.
Collection, function, host-object and struct fields cannot declare defaults. They
start as null or use their own field defaults. Declared defaults apply to
`Position p;`, `Position()` and missing fields in lenient JSON decoding.
The compiler evaluates defaults once and stores them in the type table and the
image. The host boundary reuses those values. [Host field defaults](HostBindings.md#struct-field-defaults)
are checked when the host defines or updates the field and when a schema is
loaded. Floating-point values and active vector components must be finite.
String defaults use the same 32,767-byte limit as decoded string literals
and must contain valid UTF-8 without NUL.
Nonconstant field initializer expressions, methods, and `const` struct declarations
remain deferred. Copying a struct copies its nested struct values, while its
collection fields keep their shared-container identities.

Structs have independent values in declarations, assignments, by-value arguments,
constructor fields and returns. This includes nested structs. Each argument keeps
its value from the point where it was evaluated, even if a later argument changes
the same variable. For example, given `Item a = Item(10);`, a call to
`Read(a, a.hp = 7)` passes a first argument with `hp == 10` and a second
argument of `7`. The caller's `a.hp` is then `7`. The compiler can
[share read-only arguments](TypedStorage.md#read-only-struct-arguments) when
these rules are preserved.

An indexed list read into a local struct and each `foreach` iteration
observe the field values at the time of the read. A later call that changes
the original record cannot change those values. A collection inside the
record still refers to the same collection. The compiler can
[save just the fields used](TypedStorage.md#read-only-row-iteration).

Different struct names remain incompatible even when their fields have identical
names and types. Whole-struct assignment completes its right-hand value evaluation
before replacing the destination value.

The backend stores a struct as a flat field list. Nested structs occupy nested
field lists; individual fields and the root are not boxed into alias cells.
The clone helper recursively copies nested structs. There is no in-place assignment
helper to preserve field aliases. Recursive by-value layouts and struct `==`/`!=`
are rejected. A struct value itself can never be null.

The owning host-call API marshals structs against their exact registered fields.
Host schemas can declare nominal structs and use them in properties, method
arguments and results. Structs crossing a value boundary copy nested struct fields;
collection fields retain their container identity. Transitional generated helpers
report runtime errors at the user callsite and are omitted from user-facing error
stacks. User module functions and lambda bodies retain their own source locations.

## Vectors and quaternions

`Vector2`, `Vector3`, `Vector4`, and `Quaternion` are distinct value types with
float32 components. Reading a component produces the ordinary binary64 `float`;
writing narrows with the inherited float32 rounding and overflow rules.
Integer constructor/component arguments widen to `float` before storage.

```cpp
Vector3 position = Vector3(1, 2, 3);
Vector3 copy = position;
position.x += 2.0;
Quaternion rotation = Quaternion(1, 0, 0, 0);
float real = rotation.w;
```

Call these constructors by type name without an import. They accept either no
arguments or exactly the type's component count.
Vector constructor order is `x, y, z, w` up to its dimension. Quaternion order is
**`w, x, y, z`**, matching the inherited host API; `.w` selects the first stored
component and `.x` selects the second. Default vectors are zero; a default
quaternion is the identity `(1, 0, 0, 0)`. `Vector4` and `Quaternion` cannot be
implicitly interchanged.

Named component accesses are resolved during type checking and lowered to fixed
indices. Missing components, such as `Vector2.z`, are compile errors. Assignment,
numeric compound assignment, and pre/post-increment/decrement write back to the
containing vector. For lists, arrays, and maps of vectors, `positions[i].z = 9.0`
changes only `z` in the selected element. A map component write requires an existing
key, including for plain `=`. Every alias of the container sees the
update. A vector previously copied from that element and other elements initialized
from the same vector keep their own values. The RHS, container and index are evaluated
once each, in that order. The same rules apply to `Vector2`, `Vector4` and `Quaternion`.
Scalar results of component mutations reflect the stored float32 value. A postfix
result preserves the previous component value. Standalone component writes skip the
final component read.

Vectors copy by value through declarations, assignment, script arguments/returns,
and struct fields. Language references, including `Vector3&`, component references,
and host-property references, are rejected. Vector indexing is unsupported.

Whole vectors and quaternions do not support `==`, `!=`, `<`, `<=`, `>` or `>=`.
For example, `a == b` with two `Vector3` operands reports the operator and
both types at the comparison site. Compare the components you need explicitly.

```nc
bool SamePosition(Vector3 a, Vector3 b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z;
}
```

Comparing a vector or quaternion with `null` using `==` or `!=` reports that
the type cannot be null. See the [vector sample](../Samples/neocore/scripts/vectors.nc).

`Vector2`, `Vector3`, and `Vector4` support addition/subtraction with the same
vector type, unary `+`/`-`, multiplication by a numeric scalar on either side,
and division of a vector by a numeric scalar. `+=`, `-=`, `*=`, and `/=` follow
the same type rules. Dimensions cannot mix; vector-vector multiplication,
scalar/vector division, and Quaternion arithmetic are rejected. Quaternion is
a distinct rotation type, not a four-component arithmetic-vector alias.

Arithmetic preserves the inherited vector rules: a scalar multiplier/divisor is
rounded to float32 before the component operations, and vector arithmetic uses
float32. This differs from explicitly reading a component and doing binary64
scalar arithmetic before writing it back. Float32 zero division follows IEEE
infinity/NaN behavior. Scalar-first multiplication still evaluates its scalar
expression first; lowering never swaps source side effects to reuse a VM operation.

The [vector and quaternion functions in `math`](API.md#vector-and-quaternion-precision)
use binary64 intermediates and store vector results as float32 components.
`Dot3` returns a binary64 scalar. `Lerp3` and `quat_slerp` retain their float32
weight conversion, and `Normalize3` retains its float32 fallback test.
These conversions leave the [slot representation](TypedStorage.md#eight-byte-representation)
unchanged.

Host vector properties additionally support whole-vector compound operations and
component writes. The compiler first
evaluates the right-hand side, evaluates the receiver path once to capture its ID,
calls the getter, updates the copied vector, and calls the setter. Both callbacks
independently resolve the same receiver ID. A component write needs both a getter
and a setter, as does a whole-vector compound operation; plain whole-value
assignment only needs a setter. If the object is deleted
during the getter, the setter fails before entering host code. A detached local
vector copy is independent; mutating it does not implicitly call a host setter.

## Typed arrays

`array<T>` uses the existing native array storage with a fixed element type.
Supported elements are `int`, `float`, `bool`, enums, `Vector2`, `Vector3`, `Vector4`
and `Quaternion`. Integers and enums use int64, floats use binary64 and vectors
retain float32 components. An array variable without an initializer starts as `null`.

Script declarations and [host registration](HostBindings.md#schema-and-execution-connections)
use the same element rules for `array` and `array32`. The type registry rejects
unsupported elements before assigning a type ID. Use `list<string>` for strings
or `list<T>` for structs, objects, nested collections and function values.

```cpp
array<int> counts = array<int>();
array<float> weights = array<float>(4, 1.5);
array<Vector3> positions = array<Vector3>(4);
positions[0] = Vector3(1, 2, 3);
positions[0] += Vector3(0.5, 0, 0);
positions[0].x *= 2.0;
```

`array<T>()` creates an empty array with the type's default fill.
`array<T>(size)` uses that default; `array<T>(size, fill)` evaluates size first,
then the compatible fill value once. Default scalar fills are zero/false,
enums use their zero member, vectors are zero and Quaternion defaults to identity.
Integer fill values widen for float arrays. Array types are invariant: `array<int>` cannot
be assigned or passed as `array<float>`, and `array<Quaternion>` differs from
`array<Vector4>` despite shared backend component storage. Likewise `array<State>`
and `array<int>` are distinct. Compact arrays do not accept enums.

Supported methods are:

| Method | Result | Behavior |
| --- | --- | --- |
| `len()` | `int` | Returns the number of elements. |
| `resize(size)` | `void` | Preserves retained elements and initializes growth with the constructor's saved fill value. |
| `append(value)` | `void` | Adds one value compatible with the element type. |
| `reserve(capacity)` | `void` | Reserves storage without changing length. |
| `clear()` | `void` | Removes all elements, leaving an empty array. |
| `clone()` | Same array type | Creates an independent container with the same elements and saved fill value. |
| `copy_from(source, sourceStart, destinationStart, count)` | `void` | Copies a range from an array of the same declared type into existing elements. Overlapping ranges use the original source values. |
| `fill(value)` | `void` | Replaces existing elements without changing length or the saved fill value. |
| `find(value)` | `int` | Returns the first matching zero-based index, or `-1` if absent, including in an empty array. |
| `contains(value)` | `bool` | Returns whether a matching element exists. |

`copy_from` counts elements from zero and preserves the destination length and saved
fill value. A null array, a negative argument or a range extending past either end
raises a runtime error before any element changes. For a zero count either start
may equal its array's length.

Search uses the element equality rules; floating-point searches are exact, not
approximate. Methods taking a value check compatibility with the element type.
Resizing reuses the saved fill value even after shrinking, clearing, or calling
`fill`. This rule also applies to [host array resizing](Embedding.md#programs-instances-and-values)
in C++, the C ABI and C#. Array indices and sizes must have type `int`.
Bounds remain runtime checks, and sizes above `INT32_MAX` are rejected before
narrowing. Negative constructor sizes and reserve capacities fail; negative
resize sizes retain the inherited rule of clamping to zero.

Array assignment, function parameters, and returns share the container. Rebinding
one variable leaves other aliases unchanged. Reading a vector element returns an
independent value, while `positions[i].x = value` updates the stored element.
Assignments evaluate the RHS first, then the array and index once in that order;
component writes read and update the selected vector after those evaluations.
Compound operations and pre/post-increments preserve their stored/previous results.
Array variables and elements cannot bind language references.

`array32<int>` and `array32<float>` use the same constructor/index/method forms
with compact four-byte storage. Their scalar expressions use ordinary int64 and
binary64 values. Stores reject int32 overflow and round float32 values according
to the common narrowing rule; compound/prefix results return stored values.
Ordinary and compact array types are distinct and do not implicitly convert.
Typed host marshaling and bulk copying preserve the declared storage width.
String/struct/native-object elements, nested arrays and array literals remain
unsupported. Mismatched writes fail during type checking, including a float
written to an integer array.
The typed path emits dedicated storage instructions and compile-time write
sequences rather than runtime array helpers. Bounds and allocation checks remain.
The transitional source bridge and other generic VM paths still exist; this does
not make the complete runtime tagless.

The [particles sample](../Samples/neocore/scripts/particles.nc) updates position
and velocity Vector2 arrays and compares every step with scalar array references.
It uses small, exactly representable inputs and checks a fixed checksum without
timing the workload.

## Lists, maps, sets, and iteration

The collection forms are `list<T>`, `map<K, V>`, and `set<T>`. Lists and map
values can contain scalar, vector, struct, collection, function, or object values.
Map keys and set elements can be `int`, `string` or an enum. Enum keys use their
integer codes for hashing and retain the declared enum type during iteration.
[Host type registration](HostBindings.md#schema-and-execution-connections),
schema JSON import and bytecode image loading enforce the same key restriction.
Nested collections and collection fields in structs are supported. Collections
default to null. Reference-typed list elements and map values may hold null.
Value-typed elements cannot. Assigning null to a nullable list element preserves
its index and the list length. Use `items.remove(index)` to remove the element
and shift later elements down. A null map key or set element is invalid even
when its declared type is `string`. Insertion and set construction reject it at runtime.
Language element references remain unsupported. Mutable collection types are invariant.

The compiler rejects `==` and `!=` between two collections, including variables
that refer to the same storage. This applies to `list`, `map`, `set`, `array`
and `array32`. Comparisons with `null` work on either side. For example,
`items != null` is valid, but `items != otherItems` is a compile error even
when `otherItems` currently holds null. Compare elements explicitly when
the application needs a content comparison.

```cpp
list<float> values = [1, 2.5];
values.resize(4);
values[2] = 3;

map<string, int> counts = {};
counts["alpha"] = 2;
int present = counts["alpha"];
int optional = 0;
if (counts.contains("missing")) optional = counts["missing"];
```

List literals check every element and materialize numeric widening. Indices are
integers. `list.resize(size)` preserves retained elements and initializes newly
added numeric/bool elements with zero/false and reference elements with null.
`list.resize(size, fill)` uses an explicit fill value evaluated once. Regrowth does
not expose stale entries. Lists support indexed assignment, compatible
compound assignment, and increments/decrements. Numeric compound writes and
increments/decrements lower through checked `ci64write`/`cf64write` intrinsics.
They emit element reads, typed arithmetic, and ordinary writes without generic
compound-arithmetic instructions or runtime numeric type dispatch. Receiver, index,
and RHS evaluation follow the same RHS-first rule as array writes, including
prefix/postfix results. Plain list/map assignment also follows this rule and
preserves its stored value when used as an expression.
For scalar fields of structs in a list or map, both `ships[key].hp = n` and
`ships[key].hp += n` evaluate the RHS first, then the target collection and its
key once each. If the RHS replaces the entry, the write updates the replacement.
An index written on both sides is evaluated twice, first on the right.
Numeric prefix/postfix updates also resolve the target once and return the new
or old field value, respectively. These rules apply to nested fields.
Plain assignment follows this order for every field type. For example,
`rows[i].job = Swap()` stores the returned coroutine in the row present after
`Swap()` finishes. If the RHS removes the map key, the subsequent lookup raises
the usual missing-key error. Structs and vectors copy by value. Collection,
coroutine, and object fields retain their shared identities, including inside a
copied struct. An assignment expression yields the stored value. A standalone
assignment does not read the field back after writing it.

Plain list/map writes snapshot a variable RHS only when evaluating the receiver or
index could change that value. Container element reads are materialized before
evaluating the target, and assignments, calls and possible host selectors retain
the conservative snapshot rules. A simple `values[i] = value` needs no snapshot
`MOV` when all three operands are unaffected local variables.

Maps accept `{}` or typed key/value literals, and gain entries through `m[key] = value`. Direct
`m[key]` reads have type `V`. An absent key always raises a runtime error
("map key not found"), including reference-valued maps. A present key may hold null
when `V` permits null. Both a literal like `{"name": null}` and an indexed write
like `m["name"] = null` create or update the entry. For repeated keys in a
literal, the last value wins, including null. A present null makes
`m.contains(key)` return true and `m.try_get(key, out value)` return true
with a null output. Use `m.remove(key)` to delete the entry.
Writing a field of a stored struct (for example, `m[key].hp = 1` or `m[key].hp++`)
looks up the existing entry and raises the same error if it is missing.
`contains` tests key existence without copying the value. `try_get` performs
one lookup for an optional read. `map.get` and its
fallback argument have been removed. Indexed reads lower to typed VM operations
selected by the key type. `contains`, `try_get` and the other map methods are
built-in API calls checked against their registered signatures. Receiver and key
are each evaluated once, in that order, before lookup. Compound
assignment and increments on a map element (`m[key] += 1`) are rejected; read, compute
and assign instead. `m.remove(key)` returns whether the key existed.

Lists support `len`, `resize`, `reserve`, `append(value[, index])`,
`insert(index, value)`, `swap(first, second)`, `remove(index)`,
`remove_swap(index)`, `pop`, `find`, `contains`, `clear`, `clone`, and `sort`.
`swap` accepts two zero-based `int` indices and returns `void`. Both must be
in range. Equal indices leave the list unchanged. Exchanging distinct
positions preserves the length and invalidates active iteration.
Removal and pop return the removed value. An invalid index or empty pop
fails at runtime. Maps support `len`,
`contains`, `try_get`, `remove`, `reserve`, `keys`, `values`, `clear`, `clone`, and `sort`.
Keys and values produce typed lists. A stored key such as `"contains"` or `"len"`
does not shadow these methods: a method call is bound to its API body at program
load and never looks the name up in the receiver.

Rebuild host libraries and recompile previously cached program images for
backend version `0189`. Existing `map.get` calls must be
replaced with checked indexing, `try_get`, or an explicit `contains` guard.

`sort` takes `fn(T,T)->bool`, where T is the list element or map value type.
Map sorting rearranges values among the existing keys, retaining inherited behavior.
The comparator runs synchronously; suspension and time-limited native sort calls
retain their runtime rejection rules. Lists and maps of structs cannot sort their
values directly. [Sort a list of indices or keys](API.md#collections) and
compare the corresponding records.

`a.concat(b)` appends the elements of list `b` after those of list `a` in a
new list. Both lists must have the same element type. Like `clone()`, this
allocates a new outer container and leaves both inputs unchanged.
Nested collections retain shared identities. Struct elements are independently
copied by clone, concatenation, map values, and each added resize fill.

For `list<T>` and `array<T>`, `find` and `contains` compare `Vector2`, `Vector3`,
`Vector4` and `Quaternion` by the numerical value of each stored component.
There is no tolerance. Positive and negative zero match, a NaN component
prevents a match, and a quaternion and its negation do not match merely
because they represent the same rotation. Direct `==` and `!=` on these
types remain compile errors.

The compiler rejects `list<T>.find` and `list<T>.contains` when `T` is a
struct or a collection (`list`, `map`, `set`, `array` or
`array32`), even when the search argument is `null`. Indexing, iteration and
`concat` remain available for these lists. Map key lookup and set membership
use the equality rules for their key types.

After `import system;`, `set<T>()`, `set<T>(typedList)`, or `system.set(typedList)`
construct a typed set. Sets support `len`, `add`, `remove`, `contains`, `values`,
`clear`, and `clone`. The following methods accept another set of the same
type and return a new set. Neither input changes.

| Method | Members of the result |
| --- | --- |
| `a.union(b)` | Members of either set, with duplicates removed |
| `a.intersection(b)` | Members common to both sets |
| `a.difference(b)` | Members of `a` absent from `b` |

`contains`, `add` and `remove` are built-in API calls like every other collection
method. `contains` returns membership; `add` returns true only for a
new element, and `remove` returns true only when an element was removed. Receiver
and element expressions evaluate once, left to right. Rebinding the receiver in
the element expression does not redirect the operation to the replacement set.
The existing storage, string normalization, mutation tracking and shared identity
rules are preserved.
Sets have no indexed assignment. Use `s.remove(value)` to remove a member.
All sets reject null elements, including `set<string>`. This applies to construction,
`add`, C++/Unity APIs and JSON decoding. A set variable itself may still be null;
`contains(null)` and `remove(null)` on a non-null string set return false.

The compiler rejects list `+` and `+=` and set `|`, `&`, `-` and their compound
assignments. The diagnostic identifies the operator and both operand types at
the operator token. It gives no replacement suggestion. For binary operators
the order of the reported types follows the source, including `1 + items`
and `items + 1`. Compound assignments retain the full operator, even
when only the right operand is a collection, as in `n += items`.
When one operand supplies the collection type, the checker
can also identify a matching literal in `items + [2]`, `[] == items` or
`lookup != {}` and report the operator error. The same rule applies inside
conditional branches, as in `items + (flag ? [1] : [2])`.
To replace a variable, write `items = items.concat(more);` or
`seen = seen.union(batch);`. A null receiver or `other` argument raises a
runtime error, including when the receiver is empty. Integer arithmetic and
bitwise operators are unchanged.

`foreach (T value in collection)` iterates lists, arrays, or sets. Map iteration
uses `foreach (K key, V value in map)`; use `map.values()` to iterate values alone.
Map and set [iteration order](API.md#map-and-set-order-and-capacity) is
unspecified and can change when deletion shrinks the bucket array.
A structural change through any alias invalidates the current iterator.
Iteration variable types must match exactly. Struct, vector and quaternion
iteration variables are independent value copies. In a loop over a list or array
of vectors, `v.z = 8` changes only `v`. The same rule applies to the value in
`foreach (int key, Vector3 v in pointsById)`.
`foreach (string character in text)` produces one
ordinary string per Unicode code point, suitable for subsequent string methods.

Lists and maps retain reference semantics: assignments, by-value parameters, and
returns share the same container. Element writes and list resizing are visible
through aliases. Rebinding one collection variable does not rebind another variable
that refers to the original container. This differs from independent struct values.

## Function values and closures

Every function value has a complete signature. Named functions can be assigned,
passed, returned, and stored in typed collections. Anonymous functions use the
same explicit parameter and return types:

```cpp
int Add(int a, int b) { return a + b; }
fn(int,int)->int operation = Add;
int result = operation(2, 3);

fn()->int MakeCounter(int initial)
{
    int count = initial;
    return fn()->int { count += 1; return count; };
}
fn()->int counter = MakeCounter(10);
print(counter()); // 11
print(counter()); // 12
```

Function types are invariant. Parameter order, parameter types and the result
type determine the signature. Parameter names and default values do not
participate. Calls through a function value must supply all arguments.
Struct arguments and results keep their value-copy rules. A script call
returns independent struct storage. The compiler can pass that result directly
to another function or assign it to a variable without a second copy.
See [fresh record transfers](TypedStorage.md#fresh-record-transfers).
Every non-void anonymous function must return a compatible value on all paths.

A call can use an anonymous function directly or select a function value with
a conditional expression. The [editor](EditorAnalysis.md) uses the declared
result type for member completion after either call.

```nc
string First() { return "abc"; }
string Second() { return "def"; }
bool ready = true;
print((ready ? First : Second)().sub(1, 1));       // b
print((fn()->string { return "abc"; })().trim());  // abc
```

Closures snapshot enclosing locals at creation. Scalars, structs, and vectors
are independent captured values, including nested struct fields and vectors
whose outer locals use internal component-write cells. Captured values persist
between invocations. Collections and native handles retain their usual shared
identities; globals remain globals. A nested invocation of the same closure sees
assignments made before the call, and its own assignments are visible on return.
The compiler records which captured bindings the closure can write, including
through an `out` argument. Only those bindings need synchronization around
nested calls, and a frame waiting on a call rereads them only when the same
closure ran again in the meantime.

Reentry preserves values that the caller has already evaluated. Suppose `x` is
3 and `Reenter()` invokes the same closure, sets `x` to 9 and returns 2.
Both `x + Reenter()` and `Pair(x, Reenter())` use 3 as their first operand
or argument. A subsequent read of `x` sees 9. Likewise, if evaluating
`index()` rebinds a captured collection `a`, the read `a[index()]` and the
store `a[index()] = 7` still use the collection selected before the index
calculation. Mutations to that collection remain visible through its aliases.

Nested returned closures retain their captures after enclosing calls finish.
Capture creation and named function references are conservatively included in
global-initialization dependency checks.

Lowering uses private factory helpers and the existing backend closure storage.
Lambda numeric expressions still use checked typed IR; lambda returns currently
use checked expressions with the transitional return path. Generated callback
frames can appear in debug stacks. This is not a replacement of the complete
backend function representation or public host callback API.

## Strings, time, HTTP, and coroutines

Single and double quotes both delimit strings. For example, `'say "hi"'`
and `"say \"hi\""` have the same value. Both forms accept `\'`, `\"`, `\\`,
`\n`, `\r`, `\t` and `\uXXXX`. Use a surrogate pair for a code point beyond
U+FFFF. A raw newline or a NUL escape is invalid. Other escape sequences
keep the backslash and the following character.

String concatenation with `..` requires at least one `string` operand. The other
operand may be `string`, `int`, `float`, `bool` or an enum. Scalars use the same formatting
as `string(value)`. For example, `"tick : " .. tick` and
`tick .. " ticks"` both work for an int. Operands evaluate once, left to right,
and chains associate left to right: `"v=" .. 1 .. 2` is `"v=12"`, while
`1 .. 2 .. "v"` is rejected at its first link. Two non-string operands, a null
literal, or any struct, vector, collection, function or host object operand are
compile errors. A nullable string variable keeps the existing `"null"` spelling.
Only `..` applies this conversion implicitly. Use `math.fixed` for a fixed
number of fractional digits.

Strings expose `len`, `sub(start,count)`, `codepoint(index)`, `find(text,start)`,
`upper`, `lower`, `trim`, `ltrim`, `rtrim`, `replace`, `replaceAll`, and `split`.
`split` produces `list<string>`. String lengths, substring positions and search
indices count Unicode code points. The compiler supplies zero for the optional
`int start` in `find(string text, int start = 0)`. Search starts at that
position or zero if negative. A match returns its absolute index in the
receiver. A missing match or a start beyond the end returns `-1`. The empty
string matches at the end. Case conversion affects ASCII letters only. `trim`,
`ltrim` and `rtrim` remove ASCII whitespace (U+0009 through U+000D and U+0020)
from both ends, the start and the end, respectively. See the
[string methods and migration note](API.md#strings).
`regex_match(pattern[, ignoreCase])` returns bool,
`regex_search(pattern[, ignoreCase])` returns `list<string>`, and
`regex_replace(pattern,replacement[, ignoreCase])` returns string. A successful
search includes the complete match at index zero followed by captured groups;
no match returns null, so compare the result with `null` before indexing it. Patterns and
subjects are UTF-8 and match by Unicode code point: `.`, a character class member and an
empty match each cover a whole character, case-insensitive matching folds letters beyond
ASCII, and `\p{...}` properties are available. Greedy repeats can backtrack
when Unicode classes overlap. Under the default LF convention this also
applies to `.` or `\N` combined with `\R` in either order, since all three
can match a carriage return. Explicit possessive repeats and atomic groups
keep their usual PCRE2 semantics. Patterns can combine `\x{...}` code
points, `\xHH` and `\uHHHH`. In a script string, write `"\\x{1F600}"` to pass the
escape to the regex engine. See [string methods](API.md#strings) for literal
quoting, anchors and backreferences. `\d`, `\w`, `\s` and `\b` stay ASCII unless the
pattern starts with `(*UCP)`. `\C` is rejected, and a subject or pattern that is not valid
UTF-8 is a runtime error, so results on valid text are valid UTF-8.

`math.fixed(float value, int decimals) -> string` formats binary64 values with
0 through 9 fractional digits and no exponent notation. It rounds the actual
binary value to nearest, with ties to even, independently of the locale and thread
rounding mode. Argument types and count are checked at compilation; precision is
checked at runtime before narrowing, including constants. Negative results rounded to zero lose
their minus sign. Display and round-trip formatting use `nan`, `inf` and `-inf`
for NaN, positive infinity and negative infinity, respectively.
The C++11-compatible formatter uses bounded integer arithmetic and stack buffers.

`system.time`, `time_ms`, `utc_date`, `utc_time_ms`, `utc_parts`, `utc_format_ms`,
and `utc_parse_ms` have checked signatures. UTC parts are `map<string,int>`.
`system.clock() -> float` returns monotonic elapsed seconds from the first call
in the loaded library. All instances share that origin across suspension and
reset. See [elapsed time](API.md#utc-durations-and-elapsed-time).
`TimeSpan` and `Stopwatch` are nominal opaque library objects requiring
initializers, normally `system.time_span(...)`, `time_span_ms`,
`time_span_seconds`, or `system.stopwatch()`.
TimeSpan exposes `total_milliseconds`, `total_seconds`, `parts`, `format`,
`add`, `subtract`, and `compare`. Stopwatch exposes `elapsed`, `elapsed_ms`,
`elapsed_us`, `elapsed_seconds`, `start`, `stop`, `reset`, `restart`, and
`is_running`. TimeSpan arithmetic returns new spans; Stopwatch methods share
the same watch through aliases. Checked signatures preserve the backend's
overflow, format, date-range, and monotonic-clock runtime checks.

`AsyncRequest request = system.async_create();` creates an HTTP request object;
the inherited `aysnc_create` spelling is also accepted. `get(timeoutMs,url,callback)`
and `post(timeoutMs,url,body,callback)` require `fn(bool,string)->void` callbacks.
The other methods are `add_header(string,string)`, `wait()->bool`,
`status_code()->int` and `close()->void`. The status query reads the HTTP
code without waiting. It returns zero until completion or if no code is available.
Before storing a header, `add_header` requires a nonempty ASCII HTTP token
as its name and rejects ASCII controls other than horizontal tab in its value.
A violation raises a runtime error at the call site for every transport.
The host supplies a transport through `CompileOptions.httpTransport`; the library
does not make an untyped host member available. Callbacks execute on the owning
script worker during `wait()` or `void system.async_poll()`. A pending wait
suspends the instance with or without host limits. Polling handles the current
batch without waiting for new responses. A finite timeout covers queue
time and transfer time. Repeated waits share the deadline set by `get` or
`post`. The [HTTP reference](API.md#http-and-asynchronous-requests) specifies
queue expiration and late completion. Backend reentry, suspension and
error-unwinding rules still apply.

`system.jsonEncode(value, sortKeys = false)` produces a string from the expression's
static type. `system.jsonEncodeOrNull(value, sortKeys = false)` instead returns null
on an encoding failure and records the reason in `system.jsonError()`; successful
encoding clears it. An encoded null reference is the string `"null"`, not failure.
Imported struct diagnostics use the original qualified module/type name, including
after an image round trip; internal nominal names still determine type identity.
`system.jsonDecode<T>(text)` requires an explicit supported target
type and returns exactly that type; nested collection arguments are supported.
Both require `import system;`. Structs use JSON objects with their declared field
names, and all fields/elements are checked during conversion. Maps support string
and enum keys. Enum values use integer codes and enum keys use canonical decimal
strings. Functions, native IDs, coroutine/service handles and maps with `int`
keys are rejected recursively at compile time. Malformed text or a value that
violates the declared shape is a runtime error. This syntax is specific to built-in
operations. Host callbacks can use `HostCall::ReturnJson` to decode against their
declared return type in the calling program. See [JSON.md](JSON.md).

After `import jobs;`, `jobs.open` returns a nullable `JobPool`. Its methods use typed numeric arrays to exchange data with separate worker runtimes. `pool.run` returns `list<JobResult>` in input order. Its wait ends at the earlier of the script batch deadline and the current host execution deadline. A suspended caller resumes with the results already stored. Each result has `ok`, `error`, `floats` and `ints` fields. Worker exports are resolved by name at execution. A file that does not import `jobs` can use `jobs`, `JobPool` and `JobResult` as ordinary names; [Script modules](#script-modules) gives the rule and the entry-file restriction. See [parallel jobs](Jobs.md).

After `import coroutine;`, `coroutine<fn(int)->void>` describes a coroutine whose
entry takes an int and returns void. `coroutine.create(function)` fixes that
signature; `resume(handle,args...)` checks it on every call, `status(handle)`
returns a string, and `close(handle)` closes the handle. Entry arguments are
consumed at initial start. Subsequent resumes supply the same checked signature.
The VM checks the [64-level resume limit](API.md#coroutines) before switching
contexts. A rejected target stays suspended. Creating a handle and resuming
an execution paused by the host both leave the nesting depth unchanged.
`yield;` suspends the running coroutine and returns control to the code that
resumed it; a function called from the coroutine can yield for it. `yield;` is
valid only while a script coroutine is running. Outside one, including an export
called by the host and a job worker export, it is the runtime error
`yield is not allowed outside a coroutine`; at file scope it is a compile error.
Use `sleep(0)` to return control to the host for one resume. Coroutine values
are distinct from host-driven `Instance::Resume`; the public scalar host boundary
does not marshal coroutine handles.

## Script modules

**Fixed policy — one path per file module.** Do not change this rule or
reintroduce automatic fallback. The console, language server and debugger
resolve `import util;` to `util.nc` beside the importing source by default.
The console and standalone language server accept `--lib-path <directory>`.
The debugger accepts `libPath` in its launch request. VS Code uses
`neoCore.libPath` for both tools unless the launch specifies its own
`libPath`. An explicit empty override selects the default beside each
importer for that launch. A nonempty path selects one fixed
directory for every file import, including nested imports and `jobs.open`
worker modules. The entry file keeps its own path. Built-in modules are
resolved without file lookup.

Use only the selected path. A missing file, a directory in its place or a
read failure must stop loading and report that path. Never try `Lib`, a parent
directory or any other location. The language server may use an open document
at that exact path. Custom embedding hosts supply their own module mapping.

**Windows source paths.** The console, debugger and language server
make the selected path absolute, resolve `.` and `..` and apply the configured
case policy. They keep the drive chosen by the caller, including a `subst`
drive, and preserve short directory names such as `RUNNER~1`. Disk reads and
open editor buffers use the same source name for breakpoints, definitions,
diagnostics and changes to nested imports.

Use one spelling per file throughout a session. For example, when `W:`
maps to `D:\Project`, open `W:\util.nc` and set its breakpoints through
`W:` if the module was loaded through `W:`. The tools do not merge a mapped
path with its target or a short path with its long form. Project access
through directory junctions and symbolic links remains outside the supported
scope of the debugger and language server.

`import name;` and `import name as alias;` resolve `.nc` source through the host's
`CompileOptions.moduleLoader`. A dependency initializes at its first import site,
after preceding importer statements and before following ones. Repeated imports
share the same module state within an instance. Only `public` members are visible
across modules, including `public struct` and `public enum` types. Visibility is
set by the file-scope declaration. Calls, constructor expressions and assignments
during module initialization leave it unchanged. A local declared in a branch
belongs to that branch even when the body has no braces.

Use `alias.Type` in every type position, including local, parameter and return types,
generic arguments such as `list<alias.Type>` and `map<string, alias.Type>`, function
types and constructor calls. All importers share one type identity. `export struct`
and `const struct` are rejected. A private struct may still appear in a public
signature. Importers can use such values but cannot name their type.

Function IDs and source file IDs have separate limits. Function ID 0 belongs
to top-level code. A separate optional `FUNT_INIT` function prepares globals
when a worker is created. The image's unsigned 32-bit code size in bytes and
available memory can limit the program before it exhausts function IDs.

The entry file has file ID 0. Imports can add up to 65,535 distinct source
files per compilation, with or without debug information. The loader's
`sourceName` identifies each file. Repeated imports and aliases of the same
file share one ID. Built-in modules use no file IDs. Import nesting remains
limited to 128 levels below the entry file. The program-wide limits on constants,
functions and globals still apply across all files.

Only `public` may modify an enum declaration. Both `const enum` and `export enum`
are compile errors. `public enum` exposes every member.
A public variable, constant, function or struct cannot expose a private enum,
including through a collection, a nested field or a callback signature.
Imported `export` declarations do not expose new entry points to the outer host.
Private module declarations are isolated by name rewriting. The compiler rejects
self-imports, cycles, inconsistent loader results and untyped module contents.
Diagnostics translate rewritten locations back to the source module.
Duplicate declarations and global initialization errors use the variable
or function name written in that module.
The runtime `system.load`/`pcall` functions have been
removed from the backend: module contents must pass the same static frontend as
the root script.

The names of a built-in module are built-in only in a file that imports it. They
are the module name (`math`, `system`, `coroutine` or `jobs`) and the types its
import declares (`JobPool` and `JobResult` for `jobs`). In a module that does not
import the built-in module they are ordinary identifiers, isolated like any other
name. Whether another file imports the built-in module, and in which order, does
not change this. A public member with such a name is read as `alias.name`.
A module name is an identifier of the file when it appears at least once without
a following `.`, as in a declaration. A file where every use is `name.member` has
omitted the import and reports `name must be imported before use`. A module must
therefore import `jobs` to use `JobPool` and `JobResult` as types. The type
notation `coroutine<...>` needs no import and is unchanged.

The entry file is not rewritten. It cannot declare a variable, parameter or
function with the name of a built-in module that another module of the program
imports, nor a struct or enum named `JobPool` or `JobResult` when another module
imports `jobs`. The compiler reports `names a built-in module imported by another
module; rename it in the entry file`, or `names a type of the built-in module`
for the two types. A module alias cannot be any of these names. A struct cannot
be named `coroutine` in any file.

The console, debugger and language server use the spelling of the import
when opening its file. On Windows they default to lowercasing ASCII letters
in source paths and import cache keys. For example, `import wallet as a;` and
`import Wallet as b;` share one initializer, one set of globals and the same
public types on a typical Windows volume.

For a case-sensitive Windows folder, pass `--preserve-path-case` or set
`neoCore.lowercasePaths` to `false` in VS Code. Source paths, cache keys,
breakpoints and open editor documents then distinguish `Wallet.nc` from
`wallet.nc`. The drive letter still identifies the same volume in either case.
On Unix, the tools always preserve case in source paths and distinguish the two
import keys. The operating system determines whether both files can exist.
Neither setting changes identifier spelling or permits a second lookup path.

## NeoCore benchmark programs

[Samples/bench/check.nc](../Samples/bench/check.nc) runs the eight benchmark algorithms
with small inputs and checks expected results without timers. The full
[Samples/bench/bench.nc](../Samples/bench/bench.nc) retains the original workloads and
iteration counts, using explicit types, `string(value)`, and checked `map[key]` reads.
All queried map keys are present; missing keys raise runtime errors.

These adaptations preserve the intended work and results, not identical bytecode or
instructions. The backend combines dedicated numeric instructions with generic VM
operations and generated helpers; resizing, struct copies, and method adapters have costs.
Run the correctness program before timed comparisons and use non-debug mode for
timing. Ask the user before starting timed benchmarks. Historical comparison reports
describe their measured snapshots, not the current NeoCore build.

## Remaining language design boundaries

`int32` and `float32` are not public scalar types. Compact storage belongs to
`array32<int>`, `array32<float>` and vector components. Mutable collection types
are invariant. Missing map keys fail for both reference and value
types; removal is explicit. Heterogeneous
collections and implicit dynamic fallback remain excluded. Script JSON decoding
uses `jsonDecode<T>` and host decoding uses an explicit registered target rather
than exposing an untyped script object.

Structs have nominal identity and value assignment. Script-defined classes and inheritance,
user-defined generics and function overloading remain deferred. Built-in collection
parameters do not imply arbitrary user generics. Registered host schemas support
structs, collections and complete function signatures; retained function values use
the same instance/lifetime rules as script calls. Trailing default-argument metadata
is supported; overloads and schema-independent image linking are not implemented. Current images require
matching schema registration order. Native object validation, callback reentry,
suspension and error unwinding remain runtime responsibilities.

## Remaining implementation stages

Host interfaces and compile defines can be exported/imported through
`HostSchemaDocument`. The console, language server and debug adapter accept
`--host` for typed declarations and `--host-impl` for synchronous mock
functions in the same program and instance. Compile errors are collected up
to a configurable bundle-wide limit. See [HeadlessHost.md](HeadlessHost.md).
Attaching a debugger to an external engine remains separate work.

1. Expand typed operations to remaining collection reads/writes and
   function argument/result transfers. Preserve the VM dispatch, frame, and
   execution-control architecture.
2. Continue replacing the private textual intermediate representation with direct typed
   bytecode. Compiler-owned slot layouts, compatible numeric temporary reuse, fixed
   numeric stores, and function/global ownership plans are implemented; see
   [TypedStorage.md](TypedStorage.md). The loader binds operations and
   release plans before dispatch. Native signatures, external values and debug
   symbols still describe values crossing these boundaries.
3. Validate loaded bytecode against type/signature metadata and compare each conversion
   stage with a preserved baseline build and matching results.
4. Extend the editor's semantic symbol model where it currently offers declaration
   scanning and checked built-in signatures. Keep typed compilation as the diagnostic
   authority; do not advertise unsupported LSP operations.
5. Continue validating host aggregates, retained callbacks, JSON, images and coroutine
   lifetime behavior across platforms. Public samples and regressions target NeoCore;
   the original dynamic corpus remains in the NeoScript repository.

Script frames, globals and collection elements have no runtime type tags.
Boundary values retain tags for host transfers and collector work. An early numeric-VM snapshot measured on 2026-10-31
found a 7.5% increase in the sum of eight case medians versus generic lowering in
the same executable; see the [historical paired measurement](TypedVmBenchmark.md).
That snapshot predates the current IR and aggregate instructions. The later
[typed IR snapshot](TypedIrBenchmark.md) of commit `fd0e229` measured the sum of
case medians at 75.1% above the archived NeoScript baseline, with `loop_sum` at
1.92× and `map_str` at 7.44×, without a paired generic-op control. The
[three-way snapshot](ThreeWayBenchmark.md) of commit `91d6d58` measured 1.14× the
Lua sum, with `loop_sum` at 1.79× and `map_str` at 6.10× Lua. The
[second three-way snapshot](ThreeWayBenchmark2.md) of commit `dca2d64` measured
1.27× the Lua sum and, in a paired run, 1.07× the rebuilt `91d6d58` executable
with byte-identical bytecode, so the difference is attributed to the executables'
layout until a layout-controlled pair says otherwise. The
[third three-way snapshot](ThreeWayBenchmark3.md) of commit `cb522bb`, after map
reads moved from generated helper calls to dedicated VM operations, measured
1.02× the Lua sum with `map_str` at 1.85× Lua and, in a paired run, `map_str` at
0.31× the `dca2d64` build. Local operand
handling, constant localization, and numeric conversion costs require fresh paired
measurements before claiming an improvement or attributing that difference.
Performance claims require paired baseline/trial runs with matching results; inherited NeoScript benchmark
numbers are not NeoCore measurements. Ask the user before starting timed benchmarks.
