# NeoCore API reference

See [parallel jobs](Jobs.md) for the `jobs.open` and `JobPool` signatures, worker exports, and result-buffer protocol.

This document describes the `.nc` frontend. The inherited VM may implement more
operations internally; those are not automatically NeoCore library APIs.
[NeoCoreApiTable.inc](../NeoSource/NeoCoreApiTable.inc) is the single declaration
table for every built-in API: one line per API, written as a signature in the
language's own syntax (`bool try_get(K key, out V value)`). The compiler checks
argument counts, types and `out` arguments from that table, the tooling lists it,
and the runtime body table is generated from the same lines. A method or function
that is not in the table (or in the host schema) is a compile-time error.
Language operations and constructors are checked by
[NeoCoreCompiler.cpp](../NeoSource/NeoCoreCompiler.cpp).

The last argument of each `NEOCORE_API` entry is a short English description
for completion. Use `\n` for extra lines about units, ranges or failure cases.
Only the editor builds the description lookup table. Script compilation does
not extract comments or serialize help text into the program image.

For a user function, put one standalone `//` or `///` comment immediately above
the declaration. Only the nearest line counts. In that comment, `\n` starts a
new display line and `\\n` displays a literal `\n`. An editor can call
`EditorFunctionDescription` on the selected item's source and declaration
offset. For imports, opt in with `ModuleEnumHints::collectFunctionLocations`
and use the corresponding module's source from the same revision.

Signatures can declare trailing constant defaults, such as `bool ignoreCase = false`.
The compiler supplies those arguments before emitting the call; native bodies receive
the full argument list and do not implement default selection. `regex_match`,
`regex_search`, `regex_replace`, `system.jsonEncode` and `system.jsonEncodeOrNull`
declare their false defaults this way. `string.sub`, `string.codepoint`, `string.find`,
`system.utc_time_ms` and `system.time_span` also declare the constant defaults listed
below. Existing `?` parameters with omission-specific
behavior remain separate. Host APIs use `HostSchema::SetMethodDefaults`; see
[HostBindings.md](HostBindings.md#default-arguments).

## Language intrinsics

`print`, `sleep`, `yield` and the scalar conversions below are checked language
operations. Collection and string sizes use the `len()` method. Types are known at
compile time. For related native classes, `object is Mover` tests a live host
handle and `object as Mover` returns the same handle or null. These operators
are specific to [native objects](ScriptAuthoring.md#native-classes-and-casts).
Conditions require bools.

`print(value)` writes one scalar followed by a console newline.
`print(value, suffix)` replaces that newline with the second scalar's
text. It adds no separator. Use `""` to continue on the same line, or
join several values with `..` to print a complete line.

```c
for (int i in 0, 3) print(i, " ");
print("end");                 // 0 1 2 end
print("HTTP status " .. 200); // HTTP status 200
```

A [host log handler](Embedding.md#script-output) receives one message per
call, with any explicit suffix and no automatic newline. The loop above
therefore sends three separate messages before `end`. If a runtime string
contains NUL, the console writes the entire string including that byte.
Log handlers receive U+FFFD for each NUL so the remaining text reaches
the host. Printing leaves the original string unchanged.

| Conversion | Accepted argument types | Example |
| --- | --- | --- |
| `int(value)` | `int`, `float`, `bool`, `string`, enum | `int(-3.75)` returns `-3` |
| `float(value)` | `int`, `float`, `bool`, `string` | `float("1.25")` returns `1.25` |
| `string(value)` | `int`, `float`, `bool`, `string`, enum, `null` | `string(true)` returns `"true"` |
| `E(code)` for a declared enum `E` | `int` | `int(E(999))` returns `999` |

When converting a float, `int(value)` truncates toward zero. Values above
the signed 64-bit range, including positive infinity, become
`9223372036854775807`. Values below it, including negative infinity, become
`-9223372036854775808`. NaN becomes `0`. Text conversions follow the
separate range checks below.

For floats, `print`, `string(value)` and `..` use up to **six significant digits**
and a decimal point (`.`) in every locale. For example, `string(1234567.0)`
returns `"1.23457e+06"`. See [number formatting](#mathematics-and-vectors)
for exponent rules and exact serialization.

`int(text)` and `float(text)` read the whole string and stop with a runtime
error when it does not match the grammar below. A null string is also an error.
The compiler applies the same decimal point and finite range rules to
[float literals](ScriptAuthoring.md#numeric-literals). It rejects `1e999`
at compile time, while `float("1e999")` fails when the conversion runs.

Decimal float literals, `Float` definitions, `float(text)`, `system.floatOr`
and [JSON numbers](JSON.md) use the same binary64 rounding rule. An exact
midpoint rounds to the neighbor whose significand ends in a zero bit.
For example, `24703606621329.720703125` rounds to `24703606621329.71875`.
A leading sign, extra leading zeros or an exponent do not change how a
magnitude rounds. `float("-0")` preserves the sign of zero. JSON follows
its own syntax and treats an integer token such as `-0` as an integer.

| Conversion | Accepted text | Out of range |
| --- | --- | --- |
| `int(text)` | Optional `+` or `-`, then decimal digits: `42`, `-7`, `+7`, `007` | Outside signed 64-bit is an error |
| `float(text)` | Optional sign, digits with an optional `.` fraction, optional exponent: `12`, `1.5`, `1.`, `.5`, `1e3`, `1.5E-3` | Too large for a finite binary64 value is an error; too small rounds to zero |

Whitespace, digit separators, a decimal comma, hexadecimal text, `inf` and `nan`
are rejected. `int(text)` does not read a fraction or an exponent: `int("12.9")`
is an error and `int(float("12.9"))` returns `12`. The errors are
`cannot convert string '12abc' to int`,
`string '9223372036854775808' is out of range for int` and
`cannot convert a null string to int`, with `float` in place of `int` for the
other conversion. Long text is shortened in the message.

After `import system;`, `system.intOr(text, fallback)` and
`system.floatOr(text, fallback)` apply the same grammar and range and return
`fallback` instead of stopping, including for a null string. Use them for saved
or user-entered text that may be damaged: `system.intOr("12abc", 0)` returns `0`
and `system.intOr("12", 0)` returns `12`.

**Migration.** Earlier builds returned `0` for unreadable text, used a leading
numeric prefix (`int("12abc")` was `12`), saturated out-of-range integers,
accepted surrounding whitespace, returned `-1` for a null string, and read
hexadecimal, `inf` and `nan` in `float(text)` only. Code that relied on any of
these should call the `Or` forms or validate the text first.

For an [enum](StaticTyping.md#enums), `E(code)` and `int(value)` preserve every
signed 64-bit code, including unnamed values. `print`, `string(value)` and `..`
use the member name when available and the decimal code otherwise. Use
`string(int(value))` to display the number for all values.

**Migration.** Calls to `toint(x)`, `tofloat(x)` and `tostring(x)` are compile
errors. Replace them with `int(x)`, `float(x)` and `string(x)`, respectively.
Keep `math.tostr(x)` when saving a float for an exact round trip. The new `enum`
keyword is reserved. Rename any variable or function previously called `enum`.

## Strings

The `..` operator accepts a string on either side and formats an `int`, `float`,
`bool` or enum on the other side as `string(value)` does. For example,
`"tick : " .. tick` accepts an integer tick count. At least one operand must be
a string. The compiler rejects aggregate values and null literals. A string
variable that contains null contributes `"null"`. Assignments and function arguments
require explicit conversion to a string.

Strings support `len`, `sub(start, count = 2147483647)`, `codepoint(index = 0)`, `find(text, start = 0)`,
`upper`, `lower`, `trim`, `ltrim`, `rtrim`, `replace`, `replaceAll` and `split`.
`split(separator)` requires a nonempty separator and returns `list<string>`.

`trim()` removes ASCII whitespace from both ends. `ltrim()` removes it only
from the start and `rtrim()` only from the end. The six characters are space
(`U+0020`), tab, line feed, vertical tab, form feed and carriage return
(`U+0009` through `U+000D`). Each method preserves interior whitespace,
embedded NULs and non-ASCII characters, including non-breaking spaces.
All three methods return `""` for empty strings and strings containing only
ASCII whitespace.

**Migration.** Earlier versions removed only spaces. For example,
`"\tHello\r\n".trim()` now returns `"Hello"` and `"\tHello\r\n".rtrim()`
returns `"\tHello"`. Check calls that rely on retaining tabs or line endings.

`sub(start)` returns the substring from `start` to the end. The compiler supplies
`2147483647`, the current maximum supported string length, as `count`; the existing
slice stops at the actual end of the string. Positions and counts use Unicode code
points, not UTF-8 bytes. `start` is required. `codepoint()` is equivalent to
`codepoint(0)` and returns the first Unicode code point as an `int`. An embedded
U+0000 counts as one code point. String methods preserve it and search past it.
`codepoint(index)` returns `-1` for an index outside the string.

`find(text, start = 0)` searches at or after `start`. The result is the
zero-based code point index in the original string, or `-1` if no match
exists. A negative start means zero. An empty search string matches at
any position through `len()`, including the end. A start beyond `len()`
returns `-1` even for an empty search string. A null search string raises
a runtime error.

```nc
string row = "가,😀,나";
int firstComma = row.find(",");                   // 1
int secondComma = row.find(",", firstComma + 1);  // 3
int last = row.find("", row.len());               // 5
int overlap = "aaa".find("aa", 1);                // 1
```

Use [successive searches](ScriptAuthoring.md#searching-a-string) to
keep the original positions without copying the remaining text. ASCII
indices are byte offsets. For valid UTF-8, `codepoint`, `sub` and `find`
share the last position. Walking a string in order takes linear work to
locate the characters. Distant random accesses can still require a scan,
and `sub` copies the requested text.

`upper()` converts ASCII `a` through `z` to uppercase. `lower()` converts ASCII
`A` through `Z` to lowercase. Both preserve all other bytes regardless of the
host locale. For example, `"café".upper()` returns `"CAFé"`.

```cpp
string suffix = "abcdef".sub(2); // "cdef"
string part = "abcdef".sub(2, 2); // "cd"
int first = "ABC".codepoint(); // 65
int second = "ABC".codepoint(1); // 66
```

Regular expressions use `regex_match(pattern, ignoreCase?)`,
`regex_search(pattern, ignoreCase?)` and
`regex_replace(pattern, replacement, ignoreCase?)`. Search returns a
`list<string>` with the complete match followed by captures, or null when
nothing matched. Patterns use [PCRE2](../ThirdParty/pcre2/NEOSCRIPT.md) syntax and match UTF-8 text by Unicode code point.
For example, `"é".regex_match("^.$")` is true, `[가-힣]` is a character range,
`ignoreCase` folds letters beyond ASCII and `\p{L}` matches letters. The classes
`\d`, `\w`, `\s` and boundary `\b` use ASCII rules unless the pattern begins with `(*UCP)`.

`\P{...}` matches a character outside a Unicode property. For example,
`\P{N}+\P{Z}` matches one or more non-numbers followed by a non-separator.
Both characters in `한글` satisfy both conditions, so the first part can
give up the last character to let the second part match.

Greedy repeats can also give back characters when a Unicode property
overlaps another class. In `\p{Xan}+\P{L&}`, the first class accepts letters
and numbers. The second accepts any character other than a cased letter.
On `a1` the first class takes both characters, then gives back `1`.
An explicit possessive repeat such as `++` keeps both characters.
Matching, searching and replacing all follow this rule.

By default, `.` and `\N` match any character except LF. They overlap with
`\R` on CR, vertical tab, form feed, U+0085, U+2028 and U+2029. In `.+\R`
the dot can give back a final CR. In `\R+.` on two CRs, the repeat gives
back the second CR to the dot. A CRLF pair matched by `\R` stays together.

Use `\x{...}` for a hexadecimal Unicode code point. The short `\x` form takes
one or two hex digits. NeoCore also accepts `\uHHHH` with exactly four hex
digits. An incomplete `\u` escape is an error. Double the backslash in a
script string to pass it to the regular expression engine.

```nc
"한글".regex_match("\\P{N}+\\P{Z}");            // true
"a1".regex_match("\\p{Xan}+\\P{L&}");          // true
"a1".regex_match("\\p{Xan}++\\P{L&}");         // false
"a1".regex_replace("\\p{Xan}+\\P{L&}", "#");   // "#"
"a\r".regex_match(".+\\R");                     // true
"a\r".regex_match(".++\\R");                    // false
"\r\r".regex_match("\\R+\\N");                  // true
"one\rtwo\r".regex_replace(".*\\R", "#");       // "#"
"한😀".regex_match("\\uD55C\\x{1F600}");        // true
"한a글".regex_replace("[\\x{AC00}-\\x{D7A3}]", "#");  // "#a#"
"xxx".regex_search("\\x{3}");                  // null
```

The pattern `\x{3}` names U+0003. Use `x{3}` for three copies of `x`.
Escaped backslashes and text inside `\Q...\E` stay literal. Outside multiline
mode, `$` matches only the end of the subject, including when it ends in a
newline. A backreference to a group that did not participate matches the empty
string. Invalid code points, the byte escape `\C`, invalid UTF-8 and exceeded
pattern, work or memory limits raise runtime errors. See the
[regex sample](../Samples/neocore/scripts/regex.nc).

## Mathematics and vectors

After `import math;`, the following names have checked signatures. Scalar numeric
inputs and results are `float` unless another type is shown; `int` arguments widen
normally. For example, `math.Clamp(4, 0, 3)` returns `float`, so assigning its result
to an `int` requires an explicit conversion. Names are case-sensitive.

| Functions | Arguments and result |
| --- | --- |
| `abs`, `acos`, `asin`, `atan`, `ceil`, `floor`, `round`, `sin`, `cos`, `tan`, `log`, `log10`, `exp`, `deg`, `rad`, `sqrt`, `trunc`, `fract`, `sinh`, `cosh`, `tanh`, `Sign`, `Clamp01`, `SmoothStep01`, `WrapAngle` | `(float) -> float` |
| `IsNaN`, `IsFinite`, `IsInfinity` | `(float value) -> bool` |
| `pow`, `atan2`, `hypot`, `fmod`, `Min`, `Max`, `Repeat`, `PingPong`, `DeltaAngle`, `RandRange` | `(float, float) -> float` |
| `Clamp`, `Lerp`, `LerpAngle`, `MoveToward`, `MoveTowardAngle`, `InverseLerp`, `SmoothStep` | `(float, float, float) -> float` |
| `Remap` | `(value, inMin, inMax, outMin, outMax) -> float` |
| `Distance2` | `(x0, y0, x1, y1) -> float` |
| `Dot3`, `Distance3`, `DistanceSquared3` | `(Vector3, Vector3) -> float` |
| `Length3` | `(Vector3) -> float` |
| `Normalize3`, `Cross3` | `(Vector3, Vector3) -> Vector3` |
| `Lerp3` | `(Vector3, Vector3, float) -> Vector3` |
| `RotateVectorByQuat` | `(Quaternion, Vector3) -> Vector3` |
| `quat_from_basis` | `(Vector3 right, Vector3 up, Vector3 forward) -> Quaternion` |
| `quat_slerp` | `(Quaternion, Quaternion, float) -> Quaternion` |
| `srand` / `rand` | `(int seed) -> void` / `() -> int` |
| `Rand01` | `() -> float` |
| `Hash32` | `(int value) -> int` |
| `tostr` | `(float value) -> string` |
| `fixed` | `(float value, int decimals) -> string` |
| `ColorRGB` | `(float r, float g, float b) -> int` |
| `ColorARGB` | `(float a, float r, float g, float b) -> int` |

`math.IsNaN(value)` returns `true` for NaN, and `math.IsInfinity(value)` returns
`true` for either positive or negative infinity. `math.IsFinite(value)` returns
`true` for all finite numbers, including `0.0` and `-0.0`. Exactly one of the
three functions returns `true` for any given `float`.

`atan2` takes `(y, x)`. Angle operations use radians. `deg` converts radians
to degrees and `rad` does the reverse. `Clamp` takes `(value, min, max)`, `Lerp` takes `(a, b, t)`, `InverseLerp`
takes `(a, b, value)`, and `SmoothStep` takes `(edge0, edge1, value)`. `Lerp` and
`InverseLerp` do not clamp their results; `quat_slerp` clamps `t` to `[0,1]`.
`Lerp` uses a binary64 weight. `Lerp3` first rounds `t` to float32 and uses that
weight for all three components. A weight of 0 returns the first endpoint and a
weight of 1 returns the second. For example, `Lerp3(a, b, 0.99999999)` returns
`b` because its weight rounds to 1. For a weight strictly between 0 and 1,
interpolating between a finite value and an infinity gives that infinity,
interpolating between two infinities of the same sign gives that infinity, and
interpolating between opposite infinities gives NaN. `Remap` applies the scalar
rule to its output range.
`math.fmod(x, y)` uses the C library remainder with a quotient truncated
toward zero. A finite remainder has the sign of `x`, including signed zero.
A divisor of `0.0` or `-0.0` returns NaN. If a zero period should produce
zero, check the divisor first, for example `float r = y == 0.0 ? 0.0 : math.fmod(x, y);`.

### Vector and quaternion precision

The script type `float` is binary64. Vectors and quaternions store float32
components. The following functions start from those stored values and use
binary64 intermediates. A returned vector or quaternion rounds each component
to float32 when the function stores the result.

| Functions | Calculation |
| --- | --- |
| `Cross3` | Both products are exact for finite float32 inputs. `Cross3(v, v)` returns a zero vector for every finite `v`, even when a product exceeds the float32 range. |
| `Dot3` | Compensated summation retains small terms when large products cancel. The result stays binary64. |
| `Length3`, `Distance3`, `DistanceSquared3` | Differences, squares and results use binary64. |
| `Normalize3` | The existing float32 squared-length test selects the unchanged fallback below `1e-8`. Otherwise the function recomputes the length in binary64 to normalize the vector. |
| `Lerp3`, `quat_slerp` | The weight first rounds to float32. Interpolation uses binary64. Quaternion interpolation uses a compensated dot product to choose the shortest arc and normalizes the result before storage. |
| `quat_from_basis`, `RotateVectorByQuat` | Basis conversion requires three nonzero axes and normalizes them in binary64. Rotation also uses binary64 intermediates. |

These rules do not change [vector operators](StaticTyping.md#vectors-and-quaternions).
A result can still overflow float32 when stored. For example, the cross
product of `Vector3(1e20,0,0)` and `Vector3(0,1e20,0)` has an infinite z component.

### Platform differences

NeoCore allows fused multiply-add instructions. The last digits of floating-point
results can vary with instruction selection and the platform math library,
including trigonometric functions, `log10`, `hypot` and `Distance2`. Rounding to
float32 can also affect branch decisions near a threshold. For cross-platform
replays, test representative inputs on the target builds. The math module
does not guarantee bitwise equality across platforms.

### Random numbers, colors and formatting

`srand` seeds the current execution worker; its seed is clamped to the signed
32-bit range. `rand` returns an integer from 0 through 32767, `Rand01` includes both
0 and 1, and `RandRange(min, max)` can return either endpoint. `Hash32` hashes the
low 32 bits and returns the signed 32-bit result widened to `int`.

Color channels are normalized values from 0 to 1, not integer bytes. They clamp
to that interval, treat NaN as zero, and truncate after multiplying by 255. The
packed `0xAABBGGRR` result is signed 32-bit widened to `int`; `ColorRGB` uses alpha
255.

For finite inputs, `math.fract(x)` returns a value in `[0, 1)`. For example,
`math.fract(-1.0e-43)` returns the largest binary64 value below 1. Display
rounding can make `print` show `1`, but `f < 1.0` is true and `int(f * 4)`
is 3 for this result.

`print`, `string(value)`, string concatenation and debugger values share one
float display format. It rounds to six significant digits, drops trailing
fractional zeros and keeps the sign of `-0`. After rounding, a decimal exponent
below -4 or at least 6 selects scientific notation. For example, `0.0001`
displays as `0.0001`, `0.00001` as `1e-05` and `999999.5` as `1e+06`.
The exponent has a sign and at least two digits. Display and `math.tostr`
round to nearest with ties to even and always use `.`, regardless of the
host locale or thread rounding mode.

Display can lose precision. To save a float and read it back, use
`math.tostr(value)` and `float(text)`. Both use `.` as the decimal separator
regardless of the host numeric locale. With up to 17 significant digits, finite
binary64 values round-trip exactly, including negative zero. For example,
a value saved as `"1.25"` reads back as `1.25` even when the reader uses a
comma-decimal locale. Older files written with a decimal comma need conversion
to the dot spelling before loading. The round trip covers finite values only:
`float(text)` rejects the text that `math.tostr` writes for infinity and NaN.

`print`, `string(value)`, `..`, `math.tostr` and `math.fixed` use `nan` for
every NaN, regardless of sign or payload. Positive and negative infinity
display as `inf` and `-inf`. The debugger uses the same spellings for scalar
values, vector components and array elements. Use `math.IsNaN(value)` to
test a number directly.

`math.fixed(value, decimals)` formats the actual binary64 value with exactly
`decimals` fractional digits, including trailing zeros, and never uses exponent
notation. `decimals` must be in `[0, 9]`; out-of-range values, including constants,
raise a runtime error. The compiler checks argument types and count. Integer
arguments widen to binary64; vector components widen from their stored float32 value.
Rounding is to nearest, with exact ties going to the even final digit:
`fixed(0.25, 1)` is `"0.2"`, `fixed(2.5, 0)` is `"2"`, and `fixed(3.5, 0)` is `"4"`.
Because binary64 `0.15` is slightly below the midpoint, `fixed(0.15, 1)` is `"0.1"`.
The decimal separator is always `.`, independent of the locale and thread rounding
mode. Results that round to zero have no minus sign; `decimals == 0` omits the dot.
NaN and infinity use the same spelling as `string(value)`. Conversion uses fixed-size
stack storage and allocates no temporary heap buffer. The runtime owns the final
string.

`Vector2`, `Vector3`, `Vector4` and `Quaternion` are explicit value types.
Call their constructors directly, for example `Vector3(1, 2, 3)` or `Quaternion()`.
They accept either no arguments or their exact component count. When migrating
older scripts, remove the `math.` prefix from these four constructors. Keep
`import math;` if the script calls a module function such as `math.Normalize3`.
Vector components use `x,y,z,w`; quaternion components and constructors use
`w,x,y,z`. Scalar component reads produce binary64 values; writes narrow to the
defined float32 representation. Quaternion defaults are the identity rotation.
See [vectors.nc](../Samples/neocore/scripts/vectors.nc) and the checked library
examples in [math.nc](../Samples/neocore/scripts/math.nc).

## Collections

`list<T>`, `array<T>`, `array32<T>`, `map<K,V>` and `set<T>` have fixed element types.
Scripts may compare a collection with `null` on either side. The compiler
rejects `==` and `!=` between two collections.
Their supported operations include size/membership queries, typed mutation,
removal, copies and iteration. Lists provide append, insert, resize, reserve
and sorting where supported by their comparator contract.

- `void list.append(T value)` adds one element at the end, growing the
  backing storage as needed. `list.append(value, index)` inserts before
  the given position. Use an index in `[0, len()]` to insert at the
  beginning, between elements or at the end.
  To use a list as a stack, call `items.append(value)` and then
  `items.pop()`. Discarding the result still removes the last element.
- `void list.swap(int first, int second)` exchanges two positions in place
  for every list element type. Both indices must be in `[0, len())`.
  An invalid index raises a runtime error before either position changes.
  Equal valid indices do nothing. Distinct indices invalidate an active
  `foreach`, even if the two values compare equal.
- `T list.remove(int index)` returns the removed element and shifts the
  following elements left. `T list.remove_swap(int index)` fills the gap
  with the last element instead. `T list.pop()` removes and returns the
  last element. All three return structs by value. Invalid indices and
  popping an empty list raise runtime errors.

`list.sort(fn(T,T)->bool)` sorts in place. `map.sort(fn(V,V)->bool)` reorders
values among the existing keys in iteration order. A key can receive a different
value. To preserve each association, sort a separate list of keys instead.
Return true when the first value belongs before the second. Comparators run
synchronously. A comparator failure stops the sort. An error retained from
an earlier [event handler](HostBindings.md#shared-runtime-programs-and-execution-instances)
does not interrupt a successful comparison.

A comparator can read the collection being sorted, but must not add, remove,
replace, swap or sort its elements. If it does, the call ends with `list was modified
during sort` or `map was modified during sort` at the line that called `sort`.
The collection keeps the comparator's changes and is not sorted. Store computed
values in another collection. When the elements are collections themselves, the
comparator can change their contents.

Struct elements and struct map values cannot use this comparator interface.
Sort indices or map keys when the original records need to stay in place.

```cpp
struct Score { int points; };
list<Score> scores = [Score(6), Score(11)];
list<int> order = [0, 1];
order.sort(fn(int i, int j)->bool { return scores[i].points > scores[j].points; });
print(scores[order[0]].points); // 11
```

List `find(value)` and `contains(value)` are compile errors for struct and
collection elements. For example, `list<list<int>>` has no implicit rule
for matching one row against another.

On lists and arrays of vectors or quaternions, `find` and `contains` require
each stored component to match exactly. For instance, searching for
`Quaternion(-1,0,0,0)` will skip `Quaternion(1,0,0,0)`. Scripts cannot
compare whole vectors or quaternions for equality or ordering. Use
[component comparisons](StaticTyping.md#vectors-and-quaternions) instead.

Arrays provide `dst.copy_from(source, sourceStart, destinationStart, count)` to overwrite existing
elements from the same array type. Both ranges are checked before writing and may
overlap. For example, `packet.copy_from(samples, 0, 12, samples.len())` keeps
the first twelve elements of an already sized packet.

Maps provide `contains(key)`, `try_get(key, out value)`, `remove(key)`, `clear` and
typed keys and values. Reading `m[key]` fails if the key is absent. For a
nullable value type, a literal entry with a null value or `m[key] = null`
keeps the key present. Both `contains` and `try_get` then return true.
Use `m.remove(key)` to delete the entry. Likewise, writing null to a nullable
list element keeps the slot until an operation such as `items.remove(index)`
removes it. `map.get` and its fallback were removed.

The following methods create a new collection of the same type. Both inputs
must be non-null, even for an empty collection. A null receiver or argument
raises a runtime error.

| Method | Result |
| --- | --- |
| `list<T>.concat(list<T> other)` | Elements in input order, retaining duplicates |
| `set<T>.union(set<T> other)` | Elements in either set |
| `set<T>.intersection(set<T> other)` | Elements in both sets |
| `set<T>.difference(set<T> other)` | Elements only in the receiver |

List `+` and set union, intersection and difference operators are compile errors,
including their compound assignments. Diagnostics name both operand types.
A null receiver for `resize`, `clone` or `values` reports the method used in the
script, including when the elements are structs. See [collection examples](ScriptAuthoring.md#values-and-collections).

Set `contains`, `add` and `remove` return bool: membership,
new insertion and successful removal respectively. Duplicate insertion and removal
of an absent element return false. String null insertion fails; null membership
and removal queries return false. A null set receiver fails for all three methods.
Map keys and set elements must be `int`, `string` or an enum. An enum can also be
a list or array element or a map value. `array32<T>` accepts only `int` and `float`.
`array<E>` stores signed 64-bit codes and defaults to the zero member of `E`.
The compiler checks operation names, argument counts and element types from the
built-in API table. These methods are ordinary API calls, not dedicated VM
instructions; only element access (`m[key]`, `a[i]`) and construction have instructions.

`map.try_get(key, out value)` performs one lookup and returns `bool`. On success it
assigns the stored value to `value`; on a missing key it returns `false` and leaves
`value` unchanged. A present null value still returns `true`. The receiver and key
are evaluated once, from left to right. A null map is a runtime error; a null string
query key is a miss. Structs and vectors are copied by value; collections keep their
shared identity.

```cpp
int value = 0;
if (counts.try_get("alpha", out value)) print(value);
```

Use `contains` when only membership matters. If you need the value,
`try_get` avoids a second lookup after `contains`. Both methods accept
integer and string keys in the interpreter and JIT. A null map still
raises a runtime error.

### `out` arguments

`out` marks an argument that an API writes back to. It is a property of a registered
API parameter (`out V value` in the declaration table, or a host method registered
with parameter modes), so any built-in or host API can declare one. The argument must be `out` followed by an already-declared writable
local, parameter or script global whose type is exactly the parameter type.
The compiler rejects read-only `for` counters, fields, collection elements and
host properties. The call copies the
variable's current value in and copies the result back afterwards, so an API that
does not write the argument leaves the variable unchanged. No reference or alias is
created.

**User-defined functions, function types, lambdas and their calls cannot use `out`;
these are compile-time errors**, as is `out` on a parameter that is not declared
`out`, or a missing `out` where one is declared. The word `out` is
[reserved](StaticTyping.md#declarations-and-functions). Give the destination
a different name, as in `scores.try_get("alpha", out score)`.

`array32<int>(count, fill)` and `array32<float>(count, fill)` use four-byte elements;
size/fill arguments are optional. Other element types are rejected. Scalar reads
remain int64/binary64. Int32 overflow is a runtime error before the store; float32
storage rounds through the shared narrowing rule. Compound assignment and prefix
expressions return the stored value, while postfix expressions return the old value.

Collections share identity. Struct and vector values stored in them retain value
semantics. Size/indices are validated before narrowing to storage indices;
allocation can still fail. A reserve request is not a guarantee of available RAM.
Examples: [list.nc](../Samples/neocore/scripts/list.nc),
[map.nc](../Samples/neocore/scripts/map.nc),
[contailer.nc](../Samples/neocore/scripts/contailer.nc).

### Map and set order and capacity

The order of `foreach`, `map.keys()`, `map.values()` and `set.values()`
is unspecified. Adding or removing an entry or reserving space can
change that order. For a stable order, sort a separate list of keys
and use each key to look up its value.

```nc
map<int,string> labels = {7:"seven", 2:"two"};
list<int> keys = labels.keys();
keys.sort(fn(int a, int b)->bool { return a < b; });
foreach (int key in keys) print(labels[key]);
```

`map.reserve(n)` makes room for `n` entries. Later removals may reduce
capacity in both maps and sets. `clear()` releases large bucket arrays
when clearing a nonempty collection and keeps small arrays for reuse.
Call `reserve` after clearing a map if you know how many entries the
next batch will contain. See the [capacity rules](TypedStorage.md#hash-table-capacity-after-deletion).

## UTC, durations and elapsed time

After `import system;`:

| API | Result |
| --- | --- |
| `time()` / `time_ms()` | Unix seconds / milliseconds as int64 |
| `utc_date(format, seconds)` | UTC formatted string |
| `date(format, seconds)` | Device-local formatted string, including DST at that timestamp |
| `utc_time_ms(year, month, day, hour = 0, minute = 0, second = 0, millisecond = 0)` | UTC Unix milliseconds |
| `utc_parts(milliseconds)` | `map<string,int>` components |
| `utc_format_ms(milliseconds)` / `utc_parse_ms(text)` | UTC text round trip |
| `time_span(days, hours = 0, minutes = 0, seconds = 0, milliseconds = 0)` | `TimeSpan` |
| `time_span_ms(value)` / `time_span_seconds(value)` | `TimeSpan` |
| `stopwatch()` | `Stopwatch` |
| `clock()` | Monotonic elapsed seconds as a `float`, including fractions |

The first call to `system.clock()` sets the origin for all runtimes, instances
and worker threads that share the same loaded NeoCore library. A new instance,
`Reset()` or loading an image leaves the origin unchanged. Subtract two readings
to measure an interval. The clock advances while a script waits or sleeps and
ignores changes to the system date. Use `system.time_ms()` for Unix timestamps.

```cpp
import system;
float start = system.clock();
sleep(500);
float elapsed = system.clock() - start;
```

The clock uses the same monotonic time source as `Stopwatch`. Earlier versions
read the platform C runtime clock, which measured process CPU time on Linux
and Android and stopped advancing on Windows after about 24.86 days.

`utc_time_ms` requires `year`, `month` and `day`; omitted time components are zero,
so a date-only call denotes midnight UTC. `time_span` requires `days`; omitted
smaller components are zero. Only trailing arguments can be omitted, and the
compiler supplies the complete argument list before execution.

```cpp
import system;
int midnight = system.utc_time_ms(2026, 11, 15); // 2026-11-15T00:00:00.000Z
int afternoon = system.utc_time_ms(2026, 11, 15, 12, 30); // seconds and milliseconds are zero
TimeSpan duration = system.time_span(1, 2); // 1 day and 2 hours
TimeSpan zero = system.time_span(0); // zero duration
```

`TimeSpan` exposes `total_milliseconds`, `total_seconds`, `parts`, `format`, `add`,
`subtract` and `compare`. `Stopwatch` exposes `elapsed`, `elapsed_ms`, `elapsed_us`,
`elapsed_seconds`, `start`, `stop`, `reset`, `restart` and `is_running`.
See [time.nc](../Samples/neocore/scripts/time.nc) for complete units and usage.

`date` and `utc_date` take Unix seconds, not milliseconds. `date` follows the
host's configured local timezone; it does not change process locale or timezone.
Local timestamp range depends on the platform CRT (Windows: 1970 through 3000;
POSIX: representable `time_t` within years 1900 through 9999). Unsupported
timestamps and invalid formats raise runtime errors. Both formatters limit output
to 79 UTF-8 bytes. Use `utc_date` for portable UTC formatting, including pre-epoch
timestamps on Windows.

Emscripten builds format individual directives with `strftime` and copy UTF-8
literals unchanged. For example, `system.utc_date("년 %Y %% %z %Z", 0)`
returns `"년 1970 % +0000 UTC"`. Local zone names and localized calendar
text depend on the host. The byte limit includes both literals and expanded
directives.

## HTTP and asynchronous requests

`system.async_create()` creates an `AsyncRequest`. The legacy spelling
`system.aysnc_create()` is also accepted. A request exposes
`get(timeoutMs, url, callback)`, `post(timeoutMs, url, body, callback)`,
`add_header(name, value)`, `wait()`, `status_code()` and `close()`.
The callback type is `fn(bool, string)->void`. The host installs the transport;
the core contains no HTTP implementation. The native console optionally links
libcurl for HTTPS, and the managed host can install its HTTP transport.
See [HTTP sample coverage](SampleMigration.md#http-and-https).

Only the instance that created the request can call its methods, even before
submission. After a reset, create a new request. Using a request from another
instance or from before a reset raises a runtime error before any callbacks run.

Call `add_header(name, value)` before `get` or `post`. The name must be a
nonempty ASCII [HTTP token](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.2).
Spaces and colons are invalid in names. A value may be empty and may contain
spaces and horizontal tabs. The VM rejects all other ASCII control characters
(including CR, LF, NUL and DEL) in [values](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.5).
Neither argument may be null. A violation raises a runtime error at
`add_header` before the header is stored or sent. The transport may impose
additional rules on individual fields or on non-ASCII values.

Each runtime sends one request at a time in submission order across all
instances. A slow request can delay the next one. Use a finite timeout for
requests that share a runtime. Create a new `AsyncRequest` for each send.

`get` and `post` start a single deadline when the VM submits the request.
Queue time counts against the timeout. The host receives only the remaining
milliseconds, rounded up. `-1` means unlimited, `0` expires immediately and a
value below `-1` is a runtime error. Values above `2147483647` retain the
existing cap of `2147483647` milliseconds.

On [WebAssembly without pthreads](Embedding.md#webassembly-with-emscripten),
creating and closing a request still works. A positive timeout or `-1` makes
`get` and `post` report `AsyncRequest requires thread support` at the call
site. The request stays ready and the VM retains no callback. A timeout of
`0` still expires immediately without a transfer. The first `wait()` returns
`false` and dispatches the timeout callback once.

### Waiting for one request

A pending `request.wait()` suspends the current instance and returns
`Suspended` to the host, even when the host sets no execution limit. Each
`Resume()` checks the same request. It can suspend again without resending
or extending the deadline. The script receives a boolean only when the
wait finishes. An available result or expired deadline needs no network wait.

| State when the VM selects the callback batch | Return value | Callback for this request |
| --- | --- | --- |
| Never submitted | `false` | None |
| Expired before the host started sending | `false`, also on later waits | Once with `false` and `"HTTP request timed out in queue"`. The host never sends this request. |
| Host still sending at the deadline | `false` | Pending. A later wait or poll can dispatch the host's result. |
| Host returned a result | `true` | Once with the transport success flag and the response body or error text |

A second `wait()` uses the original deadline. Neither a wait timeout nor
`close()` cancels an active transfer. A `false` wait result alone cannot
tell you whether a server received a POST. Avoid retrying a write on this
signal alone. The callback flag describes transport success. The supplied
transports can return `true` with an HTTP error response such as 404.

`int status_code()` reads the HTTP status supplied by the transport. It returns
`0` before submission, while the request is queued or in flight, after queue
expiration, or when the transport supplies no code. It never waits or runs a
callback. The code is available inside the callback and remains available
afterward, including through aliases and repeated waits. A transfer that fails
after receiving headers can still have a status code. Check the callback flag
before using the body.

```c
import system;
AsyncRequest request = system.async_create();
void Done(bool transferred, string text)
{
    int code = request.status_code();
    if (!transferred) print("Transfer failed " .. text);
    else if (code == 404) print("Item not found");
    else if (code >= 200 && code < 300) print(text);
    else print("HTTP status " .. code);
}
request.get(5000, "https://example.com/item", Done);
if (request.wait()) print("Completed with status " .. request.status_code());
```

### Processing responses each frame

Use `void system.async_poll()` when the same instance needs to run other
functions during the transfer. Call `Start` once, then `Update` each frame.
A poll with no ready callbacks returns immediately. A failed transfer with
no HTTP status and a request that expired in the queue both deliver callbacks.

```c
import system;
AsyncRequest item = system.async_create();
void OnItem(bool ok, string text)
{
    if (ok) print(item.status_code() .. " " .. text);
    else print("Transfer failed " .. text);
}
export void Start()
{
    item.get(5000, "https://example.com/item", OnItem);
}
export void Update()
{
    system.async_poll();
    // Continue the rest of this frame.
}
```

The transport thread publishes responses. Script callbacks run on the owning
instance when a submitted request's `wait()` finishes or the script calls
`system.async_poll()`. Reading `status_code()` alone never runs them.
Both operations dispatch ready callbacks once in completion order.
A queued timeout can precede an earlier transfer's response.

The VM selects the wait result and the end of the batch together. An active
transfer that finishes after that decision stays available for the next wait
or poll. A callback can explicitly start a nested batch. Callback code consumes
the script's execution budget and can itself suspend, for example with `sleep`.
Resume that execution before calling another function on the same instance.
The outer batch and wait result survive these interruptions.

## Coroutines

After `import coroutine;`, `coroutine.create(entry)` creates a suspended task
whose type records the entry signature. Supply the checked entry arguments on
each `coroutine.resume(task, ...)` call. Only the initial start consumes them.
A task belongs to the instance that called `coroutine.create`. Calling
`resume`, `status` or `close` on that task from another instance or after
a reset raises a runtime error and leaves the task unchanged.

A `yield;` returns control to the resumer. `coroutine.status(task)` returns
`"suspended"` before the first resume and after a yield, `"running"` for
the current task, and `"dead"` after completion or closure. While A waits
inside `coroutine.resume(B)`, B sees A as `"normal"`.

`coroutine.close(task)` ends the task. A task that closes itself stops at
the call to `close`. If B closes its waiting parent A, A does not execute
the statements after `resume(B)`.

A chain can have up to 64 active `coroutine.resume` calls. A resume from the
main script starts level 1. A yield or return frees a level, while a host
pause such as `sleep(0)` preserves the chain. Attempting level 65 raises
`coroutine resume depth exceeded` and leaves the target suspended. You can
hold more than 64 coroutine handles and resume them independently.
See the [coroutine sample](../Samples/neocore/scripts/coroutine.nc).

## Host APIs, JSON, images and tools

`system.jsonError()` returns the last script JSON operation's error message
in the current instance. A successful encode or decode clears it.

- [Embedding.md](Embedding.md): C++ program/instance ownership, calls and images.
- [HostBindings.md](HostBindings.md): static host schemas, object IDs and adapters.
- [JSON.md](JSON.md): typed script JSON conversion and host return bindings.
- [Unity.md](Unity.md): typed C ABI and managed Unity integration.
- [NeoCoreC.h](../Unity/NeoCore/NeoCoreC.h): exact C ABI declarations and ownership contracts.
- [VS Code](../Tools/vscode-neocore/README.md): `.nc` language service and debugger.

The complete accepted language contract remains in [StaticTyping.md](StaticTyping.md).
