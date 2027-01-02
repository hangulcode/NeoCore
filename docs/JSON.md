# Typed JSON conversion

NeoCore JSON decoding requires an explicit target type. Encoding uses the static
type of the source expression. Neither operation introduces heterogeneous values
or a dynamic `system.load` path into `.nc` source.

## Script API

Import `system` before calling either function:

```nc
import system;

struct SaveData
{
    int version;
    string name;
    list<int> inventory;
};

SaveData data = SaveData(1, "player", [7, 9]);
string text = system.jsonEncode(data, true);
SaveData restored = system.jsonDecode<SaveData>(text);
map<string, list<int>> groups =
    system.jsonDecode<map<string, list<int>>>("{\"coins\":[2,3,5]}");
```

- `system.jsonEncode(value, sortKeys = false)` returns a string. The compiler
  resolves the complete input type, including all struct fields and collection
  element types. `sortKeys` is a bool; true sorts JSON object keys.
- `system.jsonEncodeOrNull(value, sortKeys = false)` uses the same checked input
  type and encoder. A conversion failure returns an actual null string and records
  its reason in `system.jsonError()`, without stopping execution. Successful
  encoding clears that error. Encoding a null reference successfully returns the
  string `"null"`, which is distinct from a failed call's null result. Unsupported
  declared types remain compile errors for both encoders.
- `system.jsonDecode<T>(text)` returns exactly `T`. Its string argument is checked
  at compile time; the JSON contents are checked at runtime. `T` can be a nested
  collection, a declared struct or another supported JSON type.
  The target cannot be omitted or supplied as a runtime string.
  For a struct target, `jsonDecode` and `jsonDecodeLenient` can initialize
  a local directly from the decoded record. Assigning that local to another
  variable preserves struct value semantics. The fallback variants keep
  their existing copy behavior.
- Malformed JSON, a mismatched field or element, an invalid numeric value, and
  excessive nesting cause a script runtime error. Decoding does not return a
  partly constructed value or silently substitute an empty object.
- `system.jsonDecodeOr<T>(text, fallback)` returns `fallback` instead of failing and
  records the reason; `system.jsonError()` returns that reason, or an empty string
  after a successful encode or decode. Error state belongs to the calling instance.
  The reason starts with the JSON path of the problem,
  such as `$.gold: missing field`, `$.inventory.items[1]: expected int` or
  `$.legacyScore: unknown field`; parser failures report the byte position.
- `system.jsonDecodeLenient<T>(text)` and `system.jsonDecodeLenientOr<T>(text, fallback)`
  fill a missing struct field with its declared default (see
  [struct field defaults](StaticTyping.md#struct-values)) or the type default, and
  ignore unknown fields. Type mismatches still fail. Reading only a version header
  from an old document is `system.jsonDecodeLenient<Header>(text)` with a struct that
  declares just that field. The parser checks the syntax of the entire document.
  Ignored fields still count toward the depth limit and their keys must be valid.
  Their values do not require VM conversion.
  For example, `{"version":1,"extra":10000000000000000000}` yields version `1`.
  Declaring `extra` as `int` still produces an int64 range error.

```nc
Slot slot = system.jsonDecodeOr<Slot>(text, Slot());
if (system.jsonError() != "")
{
    Log("load failed: " .. system.jsonError());
    return;
}
```

`jsonDecode<T>` is a built-in typed operation, not general user-defined generic
function support. The [console sample](../Samples/neocore/scripts/json.nc) shows
struct, vector, nested collection and null reference round trips.

## How decoding works

### The four decode functions

| Function | Missing struct field | Unknown struct field | Type mismatch or malformed text | On failure |
| --- | --- | --- | --- | --- |
| `jsonDecode<T>(text)` | error | error | error | script runtime error |
| `jsonDecodeOr<T>(text, fallback)` | error | error | error | returns `fallback`, sets `jsonError()` |
| `jsonDecodeLenient<T>(text)` | default value | ignored | error | script runtime error |
| `jsonDecodeLenientOr<T>(text, fallback)` | default value | ignored | error | returns `fallback`, sets `jsonError()` |

All four share one decoder. The frontend checks the target type `T`, the string
argument and, for the `Or` forms, that `fallback` converts to `T`; a list or map
literal written as the fallback (`[]`, `{}`) is typed by `T`. The call is lowered to
the same internal native with a mode value, so adding a mode does not add bytecode
instructions or a second decoder.

### Failure as a value

The `Or` forms never produce a partially filled value. Decoding builds the whole
result before anything is returned, so a failure anywhere in the document discards
everything that was built and returns the `fallback` argument unchanged. The
fallback is evaluated before the call like any other argument, even when decoding
succeeds; keep it cheap (`Slot()` or a shared empty collection) or compute it once.

A null `text` argument is a decode failure like malformed text, with the reason
`$: text is null`. The `Or` forms return the fallback, so the result of a read
that can fail may be passed without a null check. `jsonDecode` and
`jsonDecodeLenient` stop with that reason. The JSON text `"null"` is a document
and still decodes to a null reference.

`system.jsonError()` returns the reason recorded by the latest script JSON
encode or decode in the current instance. This includes `jsonEncodeOrNull`,
`jsonDecodeOr` and `jsonDecodeLenientOr`. A successful operation clears the
message. Two instances sharing a program keep separate messages. The error-throwing forms also record the reason
before raising the runtime error, which is useful when the host inspects the
instance after a failed call. A successful `Instance::Reset` clears the stored
reason before global initializers run again.

### Error paths

Every decode failure starts with the JSON path of the offending value:

| Path form | Meaning |
| --- | --- |
| `$` | the whole document |
| `$.name` | struct field or object entry `name` |
| `$[3]` | array element at index 3 |
| `$.inventory.items[1]` | nested combination |

The part after the colon names the problem: `missing field`, `unknown field`,
`expected int`, `expected an array of 3 numbers for Vector3`, `null is not allowed
for int`, `vector component exceeds finite float32 range`, and so on. Malformed
text is reported by the parser before conversion starts, with the byte position of
the failure (`$.version: unexpected end of data at byte 16`). When an object
is waiting for a key, the path points to the object. For example,
`{"x":{"a":1,?` fails at `$.x`. A complete key with a missing value, as in
`{"x":{"a":}}`, fails at `$.x.a`. An incomplete number also names its
field, even when the parser reports the following comma as the error position.
For example, `{"speed":1.,"gold":3}` fails at `$.speed`. After syntax,
depth and key checks, a struct reports the first missing or invalid field in
declaration order. For `struct Pair { int first; int second; };`, the input
`{"second":9223372036854775808}` reports `$.first: missing field`. After all
declared fields pass, strict mode reports the first unknown key in input order.
For repeated keys, the last value supplies the field and its conversion result.

When a path is too long to display, the diagnostic shortens the path at a UTF-8
character boundary and adds `...` before the reason. For example, the suffix
`: integer outside int64 range` is preserved in both a runtime error and
`system.jsonError()`. Valid object keys can be longer than their displayed paths.

### Strict and lenient struct decoding

For a struct target the decoder walks the declared fields in order:

1. The JSON value must be an object; otherwise `expected an object for struct T`.
2. For each declared field, look up the key. If it is present, decode it with the
   field's type and the path `parent.field`. If it is absent, strict mode fails with
   `path.field: missing field`; lenient mode substitutes the field's declared default
   (`int target = -1;`) or, when none is declared, the type default: `0`, `0.0`,
   `false`, a zero vector, the identity quaternion, or `null` for strings,
   collections, function values and host objects. Nested structs recurse, so a
   missing inner object becomes a struct built entirely from its own defaults.
3. After the declared fields pass, strict mode reports the first undeclared
   key in document order as
   `path.key: unknown field`. Lenient mode skips this step, which is what lets an
   old document carry fields that the struct no longer declares, and lets a small
   struct such as `struct Header { int version = 0; }` read only the version.

The entire document must have valid JSON syntax. Both modes count the root
container as level 1 and reject the first object or array beyond level 64.
Keys containing `\u0000` fail at their own path, including keys nested inside
an ignored field. Lenient decoding skips VM allocation and scalar conversion
for ignored values. For example, `{"version":2,"old":[1e999,"a\u0000"]}`
decodes into `Header` with version 2. The discarded values need no float or
string representation in the VM.

Both modes reject a declared field with the wrong type, a vector with the
wrong component count, an out-of-range compact value or `null` for a value type.
Lists, arrays, sets and maps decode identically in both modes; leniency applies
inside their struct elements and values.

### Enum values and map keys

Enum values use signed 64-bit JSON integers, including in struct fields and
collections. A missing enum field in lenient mode gets its declared default or
the member with code zero. Assign explicit codes to persisted members so that
reordering declarations does not reinterpret old data.

```nc
import system;

enum State { Idle = 0, Ready = 10 };
struct Task { State state = State.Idle; };
string text = system.jsonEncode(Task(State.Ready));
Task restored = system.jsonDecode<Task>(text);
State future = system.jsonDecode<State>("999");
```

Here `text` is `{"state":10}`, `restored.state` is `State.Ready` and
`int(future)` is `999`. Unnamed codes survive a round trip in all decode modes.
`"Ready"` is a display name and cannot replace the integer in a JSON value.

A map with enum keys uses canonical signed decimal strings as JSON object keys.
For example, `{"10":3,"999":1}` decodes as a `map<State,int>` with keys
`State.Ready` and `State(999)`. Use `"0"` for zero. Negative codes use a
single minus sign. Keys such as `"-0"`, `"+1"`, `"01"`, `"Ready"` and codes
outside the signed 64-bit range fail decoding. This rule applies only to enum
keys. A `map<string,T>` retains its original keys and `map<int,T>` remains
unsupported for JSON.

### Where field defaults come from

A declared default is evaluated once when the struct is checked and stored as a
value in the type table next to the field's name and type. That value feeds three
consumers: the compiler-generated default helper used by `Slot s;` and `Slot()`,
the host-boundary default used by lenient decoding and by hosts that build default
struct values, and the saved image, whose type table carries the defaults so a
program loaded from an image decodes exactly like one compiled from source.
Because the stored value is the evaluated result, a default such as
`int mode = MODE_NORMAL * 2 + 1` or a module constant imported as `shape.LIMIT`
costs nothing at runtime and never depends on evaluation order.

### Host entry points

The C++ and C ABI entry points (`Program::ParseJson`, `HostCall::ReturnJson`,
`NcParseJson`) keep strict decoding; their callers receive the same path-prefixed
messages through `Error`. Lenient decoding and the recorded error are script-level
features of `system`.

## Host API

C++ hosts use `Program::ParseJson(typeName, json, error, strictIntegers)` and
`Program::ToJson(value, error, sortKeys)`. The C ABI exposes `NcParseJson` and
`NcToJson`; the managed Program wrapper provides corresponding operations.
The target type must exist in the compiled program's type registry.

A synchronous resource binding can return JSON through
`HostCall::ReturnJson(text, strictIntegers = true)`. Its target is the binding's
declared return type. It creates the result in the actual calling instance's
program, including calls from top-level code. It does not parse through
the program's default instance. Return its bool result from the binding callback:

```cpp
bindings.Bind(loadDocument, [](NeoCore::HostCall& call) {
    return call.ReturnJson(ReadDocument(call.String(0)));
});
```

Here `loadDocument` must already have a schema such as
`SaveData Resource.LoadDocument(string path)`, with `SaveData` registered as a host
struct. `ReadDocument` is supplied by the host. A conversion failure reports a host
call error. This helper does not turn one `LoadJson` method into a function that
returns arbitrary types based on the resource path; each binding still has a
fixed return contract.

## Direct typed decoding

Script decode calls, host JSON returns and Program::ParseJson share the same
typed reader. It borrows script text for the synchronous call. The input stays
unchanged, including when a script reuses its argument as the destination.
The reader still uses the yyjson document. It checks container depth and keys
throughout that document before filling the final VM storage. This includes
ignored fields and values hidden by a later duplicate key.

Lists and records receive values directly in their final slots. Records keep
one parser pointer per declared field to resolve duplicates and report errors
in declaration order. Maps visit key pointers in reverse and fill each key
only once. Arrays use their declared element width. Sets insert checked values
into their final table. This avoids a second VM tree, map snapshots and a host
value handle per converted element. Encoding walks the source directly
with the checked type descriptor. It preserves enum keys, field names, sort
order and cycle checks without building a second VM collection tree.

The root owns partially initialized children until the entire conversion
succeeds. Failure releases that root and leaves the caller's fallback intact.
On success the decoder transfers its one owned reference into the destination.
The script path writes to the current worker's return slot. The C++ parse
path writes to the owned host value. This avoids a temporary reference drop
that would register the freshly built tree for cycle detection. Later
changes to shared values still use the normal reference and GC rules.
A list reserves space for the entire input. Its logical length includes only
the initialized prefix and the element currently being decoded. This keeps a
partly built child reachable for cleanup and skips the unused tail on failure.
The parser document stays live during construction, so peak memory depends on
the shape of the input. This is a whole-document reader.

### Direct decoder measurements

Windows x64, Intel Core Ultra 7 255HX, Clang 23.1.8, Release with IPO off.
The baseline was 477e847. The fast dispatch offsets were +16 bytes in both
executables. Each session used one warmup and five alternating rounds with
matching checksums. Tables give the median of five rounds. Each timing sample
is the best of five runs after one warmup. Negative changes mean less time or
memory. Overlapping ranges leave the direction unresolved.

| Case | Calls per sample | Before (ms) | After (ms) | Change | Ranges |
| --- | ---: | ---: | ---: | ---: | --- |
| List, map and set | 600 | 37.796 | 5.846 | -84.5% | lower |
| 64 records | 600 | 56.155 | 6.008 | -89.3% | lower |
| Integer list | 1,800 | 26.513 | 2.627 | -90.1% | lower |
| String-to-integer map | 1,200 | 37.654 | 6.222 | -83.5% | lower |
| Integer set | 1,800 | 29.289 | 5.265 | -82.0% | lower |
| Compact float array | 1,800 | 41.929 | 2.919 | -93.0% | lower |
| 64 Vector3 values | 800 | 21.810 | 2.163 | -90.1% | lower |
| 64 partial records | 750 | 62.840 | 7.880 | -87.5% | lower |
| Bad last field with fallback | 900 | 93.617 | 8.544 | -90.9% | lower |
| List encoding control | 750 | 10.499 | 10.482 | -0.2% | overlap |

The JSON suite timed repeated calls with Stopwatch.elapsed_us() and prebuilt
input strings. The integer input contains 0 through 127. The map uses keys k0
through k127. Records have five integer fields. Partial records supply two
fields and an ignored array. The failure case places a string in the final
integer field. The sum of the nine decode medians went from 407.603 to
47.474 ms. A separate standard eight-case session measured 533.997 and
538.994 ms for the sum of medians. These totals describe only their own
workload mixes.

The following independent runs sampled peak process working set in fresh
processes, including the VM, input construction, parsing and the final value.
Each process decoded one document. The figures include parser storage and do
not measure retained VM bytes.

| Document | Before (MiB) | After (MiB) | Change | Ranges |
| --- | ---: | ---: | ---: | --- |
| 1,048,576 integers in a list | 48.01 | 45.12 | -6.0% | lower |
| 1,048,576 compact integers | 47.97 | 45.13 | -5.9% | lower |
| 65,536 five-field records | 58.79 | 40.90 | -30.4% | lower |
| 2,048 maps of 128 entries | 47.43 | 38.62 | -18.6% | lower |
| 2,048 sets of 128 entries | 25.27 | 26.25 | +3.9% | higher |

The set-heavy document increased peak working set. In this path the parser
document and the final set tables coexist. The earlier implementation freed
the parser document before converting a VM list to a set. Removing intermediate
VM values does not guarantee a lower peak for every input. The encoding
control and each case in the standard session had overlapping timing ranges.

## Representation and validation

| NeoCore type | JSON representation |
| --- | --- |
| int / float / bool / string | Corresponding scalar |
| enum | Signed 64-bit integer code, including unnamed codes |
| string / collection (reference types) | null or the representation |
| list / array / compact array / set | Array of checked elements |
| `map<string,T>` | Object whose values have type T |
| `map<E,T>` for enum `E` | Object with canonical decimal keys and values of type T |
| struct | Object with the declared fields; strict decoding requires exactly those fields, lenient decoding fills missing fields and ignores extras |
| Vector2 / Vector3 / Vector4 / Quaternion | Array with exactly 2 / 3 / 4 / 4 numeric components |

JSON stores array elements without a constructor fill value. If a decoded
array grows, new elements use the element type's default. For example, an
`array<Quaternion>` grows with `(1, 0, 0, 0)` and an `array<Vector4>` grows
with `(0, 0, 0, 0)`.

Quaternion component order is `w,x,y,z`. A `float` target accepts a JSON number
that rounds to a finite binary64 value. For example, `10000000000000000000`,
`10000000000000000000.0` and `1e19` decode to the same value, including inside
collections and struct fields. Large integers can lose precision when rounded.
The reader rounds decimal fractions to the nearest binary64 value, with ties
to even, as do [script float literals and conversions](API.md#language-intrinsics).
JSON still requires a digit on both sides of a decimal point and rejects
a leading plus sign or redundant integer zeros. Write `-0.0` to preserve
negative zero. A JSON integer token `-0` has the integer value zero.
Vector components and `array32<float>` elements must also fit finite float32.
Integer and enum targets require signed 64-bit integer values. Fractional JSON
numbers cannot silently become integers. Each `array32<int>` element must also
fit a signed 32-bit integer. Decoding `[0,2147483648]` into that type reports
`$[1]: integer outside int32 range`. The same detail is available through
`system.jsonError()` after `system.jsonDecodeOr` returns its fallback.

JSON maps accept non-null string keys
or enum keys. Encoding and decoding errors include the affected path, such as
`$.values.bad` or `$[1]`. Strict struct input must contain every declared field
and no extra field. The error names the first missing or unknown field.

Functions, native object IDs, coroutine handles and builtin service handles are
not JSON data. Script calls reject unsupported types recursively during compilation,
including an empty collection of functions or a struct containing a map with
`int` keys. Encoding rejects non-finite numbers and reports the JSON path,
including the component index for vectors. The reason identifies the value as
`NaN`, `+Infinity` or `-Infinity`. For example, a failed save can report
`$.player.health: non-finite float (NaN)` through `system.jsonError()`.

Nesting is bounded and cyclic collections cannot be serialized. Set decoding
applies set uniqueness.
All sets reject null elements, including `set<string>`. `[null]` fails at `$[0]`;
a null set value itself is still allowed. Lists and map values with reference types
continue to preserve null elements.
Copying or encoding a collection does not change its declared element type.

Always check `Error` or the returned C/managed result. A failed conversion is not
an empty successful object. Runtime-owned values remain tied to their program's
registry and memory domain; pass data between independent programs through JSON
or an explicit host copy, not by moving a live value handle.

For an old heterogeneous save object, declare a struct with the required fields
and use typed lists/maps for repeated data. JSON field names remain the declared
struct field names; the VM's positional struct storage is not the file format.
In strict decoding reference-typed fields must still be present in an object and
can contain JSON null; value-typed fields reject JSON null. Lenient decoding treats
an absent field as its default.
JSON exchange creates independent data and does not preserve live shared-state
identity between programs.

## Decoder cleanup measurements

These focused C++ `Program::ParseJson` comparisons use the immediately preceding
build for each change, Windows x64 LLVM-MinGW Clang C++11 Release -O3, IPO off,
without script dispatch. Each process reports the best of five trials after
warmup. One warmup round precedes five alternating rounds. Timings below are
medians with full ranges. Results and cleanup counts are checked in each run.
These measurements used a fixed allowance of 1,024 units with deferred
destruction enabled. Current builds [adjust release work automatically](GarbageCollection.md#adaptive-release),
so the historical call counts below are specific to those builds.

### Failed list construction

Decoding eight 65,536-element lists whose first item fails the string check,
including the drain after each failure, took 5.378 ms (5.083–5.669) before
and 4.682 ms (4.491–5.308) after. The ranges overlap. Each failure reported
`$[0]: expected string` and destroyed one list. Required ordinary collection
calls per failure fell from 64 to one. Parsing and initial reservation still
depend on input length.

### Map and set reservation

The decoder initially reserves at most 256 entries. When the distinct count
passes the reserved count, it reserves up to eight times the previous amount,
bounded by the input length and the VM limit. This keeps large distinct inputs
from rehashing at every doubling. Capacity can still exceed final cardinality.
The parser and the map's temporary reverse key index still scale with input
length. Duplicate map keys retain their last value.

Each trial parses one map and one set with 65,536 inputs each, drops them and
drains ordinary collection after each. The checksum adds both counts and the
map value at key `"0"`.

| Input | Before ms (range) | After ms (range) | Calls per table before / after | Checksum |
| --- | --- | --- | --- | --- |
| One repeated key and one repeated element | 5.593 (5.550–5.669) | 4.068 (3.869–4.141) | 128 / 1 | 65,537 |
| All distinct | 16.209 (16.160–17.251) | 16.683 (16.470–16.954) | 128 / 128 | 131,072 |

The repeated inputs each leave a single entry in 512 buckets, down from
131,072 buckets. The all-distinct ranges overlap.

### Transferring the decoded root

Parse a list of 8,192 records, advance pending work with the live result held,
then drop the handle and force cleanup. A fresh root previously caused 17
ordinary calls and 16,384 traversal positions. Both are now zero. The script
regression also checks that a decoded global has no pending ticket.

Eight iterations took 8.521 ms (8.195–8.720) before and 8.639 ms (7.674–8.984)
after. The ranges overlap. The checksum of 131,080 includes 65,536 returned
rows and 65,544 destroyed objects. The measured benefit is the removal of
unnecessary traversal from subsequent frames.
