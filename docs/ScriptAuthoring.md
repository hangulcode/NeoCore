# Writing NeoCore scripts

NeoCore source uses `.nc` and explicit static types. The compiler rejects unknown
names, incompatible assignments, invalid calls, and unsupported syntax before VM
execution. See [StaticTyping.md](StaticTyping.md) for the detailed language rules
and [API.md](API.md) for the current library surface.

Save every `.nc` file as [UTF-8](StaticTyping.md#source-encoding). A leading
UTF-8 BOM is optional. If a comment was pasted from a file in a different
encoding, convert that file before copying its text. A NUL byte (`0x00`)
stops compilation even inside a comment or string. If the editor shows no
character at the reported position, check the file in a hex viewer.

## Declarations and functions

When migrating older scripts, rename identifiers spelled `is`, `as` or `out`
in both declarations and uses. For example, change `int out = 0;` to
`int output = 0;` and pass `out output` to `try_get`. Keep the keywords
in `item is Mover`, `item as Mover` and `import tasks as t;`.

Punctuation can separate a keyword from the next expression. For example,
`return(hp);` and `return (hp);` return the same value in a function or
lambda. The same spacing rule applies to `else++x;`, `for (int i in(n), 3)`
and `case(3):`. Keep a space between words. `returnhp` is a single name.

```cpp
import math;

int count = 0;
float scale = 1.5;
string label = "particles";
bool enabled = true;

int Add(int a, int b) { return a + b; }
void Update(float dt) { count += 1; }
export int ReadCount() { return count; }
```

`int` is signed 64-bit; `float` is binary64. Vector components use float32.

File constants can use ordinary names such as `n` and `value`. For example,
with `const int n = 2;`, `items.resize(5)` still sets the length to five, and
`items.resize(n)` sets it to two. This also applies to lists of structs.

Named functions may provide trailing constant defaults, for example
`int Add(int a, int b = 1) { return a + b; }`. `Add(4)` compiles as `Add(4, 1)`.
Defaults may use earlier constants, scalar literals, enum members, constant enum
conversions, nullable `null` and constant vector/Quaternion constructors. They
cannot read variables or other parameters, call ordinary functions or create
collections or structs. Defaults belong to the
declaration: a function value assigned from `Add` still requires both arguments.
Required parameters cannot follow defaults, and explicitly passing null does not
select a default. Registered API defaults follow the same compile-time rule.
`var`, `fun`, pointers, `T&`, and user-declared `int32`/`float32` scalars are not
part of NeoCore. Functions always declare their result type, including `void`.
Variables must be declared before use; functions can call later functions and
recurse. Numeric, bool, enum, vector and struct variables have defined initial values and
can never be null. Strings, collections, function values and host objects may be null
and start as null when declared without an initializer; there is no `T?` spelling.
Compare them with `null` when a value may be missing; using a null reference is a
runtime error.

`public` exposes a file declaration to another module. `export` exposes supported
functions or variables to the host. Neither keyword implies the other.
`import`, `const`, `public` and `export` are file-scope constructs.

To supply [completion help](API.md) for a function, put a standalone `//` or `///`
comment directly above its declaration. Only that line is read. Use `\n` within
the comment for a display line break. The editor gets the signature from the declaration.

```nc
// Returns the progress of a timed effect.\nA nonpositive duration finishes immediately.
float Progress(float elapsed, float duration) {
    if (duration <= 0.0) { return 1.0; }
    return elapsed / duration;
}
```

### Global variables and top-level code

An instance has its own globals before the first script statement executes.
Declarations without an initializer start with the defaults above. A declaration
such as `int count = 3;` or `int size = 2 * 16;` starts with the computed value.
Earlier constants, enum members and constant vector constructors also work.
A host can replace these values before execution.

```nc
export int count = 3;
int Next() { return count + 1; }
export int next = Next();
count = 10;
```

Before `Run` the values are 3 and 0. If the host writes 42 to `count`,
`Next` sees 42 and stores 43 in `next`. The last statement sets `count`
to 10. An ordinary assignment always executes in source order.

An initializer that reads a variable, calls user code or creates a collection
starts with the type default. Its expression runs once at the declaration's
original position and can overwrite a host write. A function called there
can suspend. Imported modules keep their first-import execution order.
Declarations still have to precede use. In the debugger, a line containing
only a prepared declaration has no executable breakpoint location.

## Enums

Declare an enum at file scope. In `tasks.nc`, for example, give saved states
explicit codes so reordering members keeps existing save files valid.

```nc
public enum State { Idle = 0, Ready = 10, Running = 11 };
public State current = State.Idle;

public void SetState(State next = State.Idle)
{
    current = next;
}
```

From another module, qualify both the type and the member.

```nc
import tasks as t;

t.State next = t.State.Ready;
t.SetState(next);
print("state = " .. t.current);
```

This prints `state = Ready`. Without `public`, the enum is private to its module
and cannot appear in a public API. State variables and `array<t.State>(size)`
elements default to the required zero member. Use `==` and `!=` with the same
enum type. Use `int(next)` to get the code and `t.State(code)` to convert it back.
Unnamed codes also round-trip. Include a `default` clause when switching on
external data. See [enum rules](StaticTyping.md#enums).

## Values and collections

```cpp
struct Position { float x; float y; };
struct Target { int id = -1; float weight = 1.0; string label; };
Position point = Position(1.0, 2.0);
Target missing;                 // id -1, weight 1.0, label null
Position copy = point;
copy.x = 3.0;

list<int> values = [1, 2, 3];
array<float> samples = array<float>(64);
map<string, int> scores = {"alpha": 10};
int score = 0;
if (scores.contains("missing")) score = scores["missing"];

for (int i in 0, values.len()) values[i] += 1;
foreach (int value in values) print(value);
```

For nullable values, assigning `null` keeps the list slot or map key. If an
older script uses `m[key] = null` to delete a key, replace that line with
`m.remove(key)`. Sets have no indexed assignment and reject `add(null)`.

```nc
import system;
list<string> names = ["Alice", "Bob", "Carol"];
names[1] = null;               // Length stays 3. Carol is still at index 2.
names.remove(1);               // Carol moves to index 1.

map<string, string> labels = {"one": "first", "two": null};
labels["one"] = null;          // Both keys are present.
labels.remove("one");          // Only "two" remains.

set<string> tags = set<string>(["red", "blue"]);
tags.remove("red");            // Remove a member by value.
```

Combine collections with methods. Each call creates a new collection, so
assign the result if you want to replace the original. The corresponding
binary and compound assignment operators are compile errors.

```nc
import system;
list<int> first = [1, 2];
list<int> second = [2, 3];
list<int> joined = first.concat(second);
set<int> a = set<int>(first);
set<int> b = set<int>(second);
set<int> both = a.intersection(b);
set<int> either = a.union(b);
set<int> onlyFirst = a.difference(b);
```

`joined` contains `[1, 2, 2, 3]`. The sets contain `{2}`, `{1, 2, 3}` and `{1}`
respectively. Both arguments must be non-null and have the same type.

Use `items == null` or `null != items` to check for a missing collection.
Comparing two lists, maps, sets or arrays (including `array32`) with `==` or
`!=` is a compile error. Compare their elements explicitly when needed.
For a `list<list<int>> rows`, both `rows.contains(row)` and `rows.find(row)`
are compile errors. To find a row containing the number 7, iterate over the
rows and call `row.contains(7)` on each non-null row.

Structs and vectors copy by value. Collections share storage: assigning a list
or map does not deep-copy it. Element/key/value types are fixed; heterogeneous
collections do not gain an implicit dynamic fallback. A map read of a missing key
always fails at runtime, including reference-valued maps. Guard optional reads with
`contains(key)`. A present null value is allowed for reference types and still has
`contains(key) == true`. For a single optional lookup, use
`bool found = scores.try_get("alpha", out score);`: a miss leaves `score` unchanged.
The output must be a writable local/parameter or script global of exactly the value
type, not a field, element, or host property. **`out` belongs to registered API
parameters only; using it in user-defined function declarations or calls is a
compile-time error.** The fallback method `map.get` has been removed.
An ordinary `array<float>` stores binary64 and `array<int>` stores int64.
Compact storage remains a separate array type; it does not introduce public
32-bit scalar declarations.

### Reading struct rows

Use a local value when you need a field from before a call. This example
prints `10` and then `7`.

```nc
struct Unit { int hp; float x; };
void Damage(list<Unit> units) { units[0].hp -= 3; }

int PreviousHealth(list<Unit> units)
{
    Unit before = units[0];
    Damage(units);
    return before.hp;
}

list<Unit> units = [Unit(10, 4.0)];
print(PreviousHealth(units));
print(units[0].hp);
```

Reading `units[i].hp` directly gets the current value. A local struct or a
`foreach` variable keeps its earlier value. Collection fields still share
their contents. Recompiled scripts can avoid copying a whole row for field
reads, including vector arithmetic and math built-ins. Passing the whole
row or editing the local can still require a copy.

### Exchanging and removing list rows

Use `swap` to exchange two positions without copying their structs. Check
both indices first. Passing the same valid index twice does nothing.
Perform swaps outside a `foreach` over the same list or a sort comparator.

```nc
import system;

struct Node { int cell; float cost; };
list<Node> nodes = [Node(1, 3.0), Node(2, 1.0), Node(3, 2.0)];
nodes.swap(0, 1);
Node first = nodes.remove_swap(0);
Node last = nodes.pop();
Node saved = system.jsonDecode<Node>("{\"cell\":4,\"cost\":0.5}");
print(first.cell);
print(last.cell);
print(nodes[0].cell);
print(saved.cell);
```

The example prints 2, 1, 3 and 4. After the swap the cells are ordered
`[2, 1, 3]`. Removing cell 2 with `remove_swap` puts the last cell in its
place, leaving `[3, 1]`. Use `remove` when the other rows must stay in order.
Assigning a removed or decoded struct to another variable still copies it
by value.

## Numeric literals

| Form | Examples | Meaning |
| --- | --- | --- |
| Decimal integer | `42`, `010`, `-9223372036854775808` | Signed 64-bit value. Leading zeros keep base ten, so `010` is ten. |
| Hexadecimal integer | `0x2a`, `0XFF`, `0xFFFFFFFFFFFFFFFF` | A 64-bit bit pattern. All bits set gives `-1`. |
| Decimal float | `1.`, `.5`, `0.25` | At least one digit on either side of the decimal point or both. |
| Float with exponent | `1e3`, `2.5E-1`, `1.e+2` | The exponent needs at least one decimal digit after its optional sign. |

Use `.` for the decimal point in every locale. The compiler rejects digit
separators (`1_000`), binary prefixes (`0b101`), type suffixes (`1f`) and
hexadecimal floats. A leading `+` or `-` is a unary operator. Without a point
or exponent a decimal literal must fit the integer range even when assigned
to a `float`.

Float literals round to the nearest binary64 value, with ties to even.
[`float(text)` and `system.floatOr`](API.md#language-intrinsics) use the same
rounding rule. Both `float x = 1e999;` and
`const float X = 1e999;` fail at compile time because the result would
be infinite. Small values may round to a subnormal number or zero.
For example, `5e-324` rounds to the smallest positive binary64 value and
`-1e-400` gives negative zero.

## Scalar conversions and strings

Write the destination type followed by one argument. For example, `int(-3.75)`
returns `-3`, `float("1.25")` returns `1.25` and `string(42)` returns `"42"`.
An `int` can widen to `float` implicitly. Use `int(value)` to convert a `float`
to an integer. `int(text)` and `float(text)` require the whole string to be a
decimal number and stop with a runtime error otherwise; after `import system;`,
`system.intOr(text, fallback)` and `system.floatOr(text, fallback)` return the
fallback for text that may be damaged. See [language intrinsics](API.md#language-intrinsics) for accepted
argument types and migration instructions. Numeric conversions, division and
shift counts keep their documented runtime boundary behavior even after static
checking.

Strings concatenate with `..`. When one operand is a string, an `int`, `float`,
`bool` or enum on the other side uses the same formatting as `string(value)`.
For example, `"tick : " .. tick` accepts an integer tick count. Both operands evaluate once,
left to right. The compiler rejects two non-string operands and struct, vector,
collection, function or host object operands. Use `string(value)` explicitly when
assigning a number, bool or enum to a string or passing it to a string parameter.

For repeated appends, keep the accumulated string on the left. You can read
a list element directly and include computed fields in the same statement.

```nc
list<string> names = ["Ada", "Lin"];
string text = "";
for (int i in 0, names.len()) {
    if (i > 0) text = text .. ", ";
    text = text .. names[i] .. "#" .. (i + 1);
}
print(text); // Ada#1, Lin#2
```

A variable that still shares its text with another value may need a copy.
In `log = log .. Name(i)`, the left operand is read before `Name` runs.
If `Name` changes `log`, the assignment still combines the original text
with the return value. If evaluating an operand fails, the assignment
does not publish a partial result. Side effects of earlier calls remain.

Use `print("score " .. score)` for a complete line. In `print(score, " ")`
the space replaces the console newline. A host receives each
[`print` call](API.md#language-intrinsics) as one message.

`print`, `string(value)` and `..` display floats with up to six significant
digits and use `.` in every locale. For example, `"score " .. 1234567.0`
produces `"score 1.23457e+06"`. For a whole-number score, keep it as an
`int` to display every digit. See [float formatting](API.md#mathematics-and-vectors).

For fixed decimal display, import `math` and use `math.fixed(value, decimals)`:
`math.fixed(2.0, 1)` returns `"2.0"`, and `math.fixed(0.25, 1)` returns `"0.2"`.
Precision is 0 through 9; exact rounding ties go to the even final digit. The
separator is always `.`, regardless of locale or thread rounding mode. This is
display formatting. Use `math.tostr(value)` and `float(text)` to save and read
back a finite binary64 value exactly.

### Searching a string

Pass the next starting position to [`find`](API.md#strings) to keep all
positions relative to the original string. This example prints `1` and `3`.
Each Korean letter or emoji here counts as one code point.

```nc
string row = "가,😀,나";
int pos = row.find(",");
while (pos >= 0) {
    print(pos);
    pos = row.find(",", pos + 1);
}
```

For a nonempty search string `part`, advance by `part.len()` to skip the
whole match or by one to allow overlapping matches. Always advance by at
least one when `part` can be empty. To read every character without a
position, use `foreach (string ch in row)`.

## Conditional expressions

Conditions require a `bool`. Use a conditional expression to choose an initial
value, argument or return value.

```nc
string key = enabled ? "b" : "a";
int selected = count == 0 ? 10 : count;
int nested = (count == selected ? count : selected) == 10 ? 1 : 2;
```

Numeric, string and object conditions are compile errors. The condition executes
once, and only the selected result expression executes. Both result expressions
must pass compile-time checking. Their types must match, except that `int`
can widen to `float` and null can join a nullable reference type. The result cannot
be an assignment target. The compiler rejects void branches. Nested conditionals
associate to the right. Parentheses can make
the intended grouping explicit. Conditional expressions also work in constant
initializers, case labels and field defaults under their existing constant rules.

Do not mechanically replace `string k = A(); if (c) k = B();` with
`string k = c ? B() : A();`: the first form always calls `A()`, while the second
calls it only when `c` is false.

## Functions as values and execution control

```cpp
fn(int)->int twice = fn(int value)->int { return value * 2; };
int result = twice(4);
```

Function types include every parameter and the return type. Closures capture
values. Retained host callbacks use the same checked signatures; instance-owned
closures cannot execute in another instance or after their owner is reset.

A `for` loop visits consecutive integers from the start up to the exclusive
end. Both bounds are evaluated once. The counter is read-only. Use a local
copy to change a value or pass it as an `out` argument. Remove the third
argument from older loops that specified `1`.

```nc
for (int i in 0, 3) print(i);       // 0, 1, 2
for (int i in 0, 3)
{
    int value = i;
    value += 10;
    print(value);                    // 10, 11, 12
}
for (int i in 0, 3) print(3 - i);   // 3, 2, 1
```

Use `while` when the body controls how far to advance.

`switch` dispatches on an `int`, `string` or enum value through a jump table.
The compiler rejects `bool` and `float` selectors.
Case labels are compile-time constants of the same type, several labels share one
clause with commas, and there is no fallthrough between clauses:

```cpp
switch (command)
{
case "start", "resume":
    Run();
    break;
case "stop":
    Halt();
    break;
default:
    Log("unknown command");
}
```

`sleep(milliseconds)` suspends the instance; hosts resume suspended instances
through `Instance::Resume`, and `sleep(0)` yields to the host once. Script coroutines
use signature-bound `coroutine<fn(...)->void>` handles after `import coroutine;`.
`yield;` returns from a running coroutine to the code that resumed it. Outside a
coroutine it is a runtime error, so use `sleep(0)` there.
See [the converted coroutine sample](../Samples/neocore/scripts/coroutine.nc).

## Modules and host objects

For `import tasks;`, put `tasks.nc` beside the file that imports it by default.
With `neocore --file main.nc --lib-path Lib`, put all file modules in `Lib`. The
[fixed single-path rule](StaticTyping.md#script-modules) forbids automatic
searches in parent directories and `Lib`. If the selected file is missing or
unreadable, loading fails even if another `tasks.nc` exists elsewhere.

A module import loads another `.nc` file and checks it with the same compiler.
Only public declarations are accessible through its alias. Use `alias.Type` to
name a `public struct` or `public enum` in declarations and generic arguments.
The compiler rejects import cycles and untyped source. A host module loader supplies
canonical source names and contents. Diagnostics and debugger locations retain
the original module.

For example, `choices.nc` can use its own public names during initialization.

```nc
public int Pick(int n) { return n * 2; }
public int quality = 0;
bool ready = true;
int first = ready ? Pick(1) : 0;
if (ready) quality = first;
else quality = 1;
```

After `import choices;`, `choices.Pick(3)` returns 6 and `choices.quality` is 2.
The variables `first` and `ready` stay private.

Debug information records a source file and a line within that file for each
instruction, so a program compiled with debug information can be of any total
size. Line numbers are kept for lines 1 to 65,534 of each source file. Code
after that still compiles and runs with debug information; its errors, call
stack frames and profile entries name the file and show `?` in place of the
line (`data.nc:?`), breakpoints cannot be set there, and a step treats that
part of the file as one line. The compiler reports each such file once, at the
first line after the limit that is not blank, with the warning
`debug information has no line numbers from line 65535 of a source file`.

Repeated calls can share the same argument and result layout. Each function
can use 65,536 distinct call preparation plans. File-scope statements count
as one function. A declaration or call can have 1,024 parameters or arguments,
a struct can have 1,024 fields and a lambda can capture 4,096 values. See
[slot and call limits](StaticTyping.md#slot-and-call-limits) and
[image limits](StaticTyping.md#instruction-encoding).

Host object types, properties and methods come from a `HostSchema`. The compiler
resolves their names and signatures. Runtime object IDs still pass through the
host resolver on use; compilation cannot guarantee that a game object remains
alive or retains a capability such as a UI component. See
[HostBindings.md](HostBindings.md).

### Native classes and casts

A host may register a native class with one parent. In the
[mini game](../Samples/neocore/minigame/README.md#native-class-hierarchy),
`Mover` inherits `GameObject.Position` and `Entity.Id`. The host supplies
`this` as a `GameObject`. The compiler uses that declared type even when
the current object is a `Mover`. Reading `this.Position` is valid.
Calling `this.MoveX(dt)` is a compile error.

```nc
void Advance(float dt)
{
    Mover mover = this as Mover;
    if (mover == null) return;
    mover.MoveX(dt);
}
```

When migrating a script, remove the former `target Mover;` declaration.
Use the cast result for derived members. A check such as `this is Mover`
returns a boolean and leaves the static type of `this` unchanged. The same
rules apply to entry files and imported modules. An upcast keeps the ID.
A failed `is` test gives `false` and a failed `as` cast gives `null`,
including for a stale handle. Native members still check liveness on access,
so a successful test before `sleep` does not guarantee success after resume.
Script-defined structs remain value types and do not inherit native members.

## Math and typed JSON

Import `math` for scalar functions, interpolation, colors, random numbers,
vectors and Quaternion helpers. Arguments and results have fixed signatures;
see [the API reference](API.md#mathematics-and-vectors) and
[math.nc](../Samples/neocore/scripts/math.nc).

Import `system` to encode a checked value with `system.jsonEncode(value)` or
decode text with `system.jsonDecode<T>(text)`. For example,
`list<int> values = system.jsonDecode<list<int>>("[1,2,3]");`.
`system.jsonDecodeOr<T>(text, fallback)` returns the fallback on failure and
`system.jsonError()` tells why; `system.jsonDecodeLenient<T>(text)` fills missing
struct fields from their declared defaults and ignores unknown fields.
`system.jsonEncodeOrNull(value, sortKeys = false)` returns null on encoding failure
and records its reason in `system.jsonError()`; successful encoding clears the error.
Structs use named JSON object fields. Enum values use integer codes. Enum map
keys use canonical decimal strings. Invalid text or a schema mismatch is a
runtime error; missing and extra struct fields are rejected. See [JSON.md](JSON.md).

## Run and debug

```sh
neocore --file Samples/neocore/scripts/hello.nc
neocore --debug --asm --file Samples/neocore/scripts/hello.nc
neocore --smoke
neocore --debug-smoke
neocore --compiler-error-regression
```

The console without arguments presents the sample menu. `--asm` prints bytecode;
`--debug` includes runtime source information. With `--debug`, `--asm` prints a
line of an imported module as `file:line`, where `file` numbers the modules in
the order the bundle first reaches them and the entry file is 0. The
[VS Code extension](../Tools/vscode-neocore/README.md) uses the typed `--lsp` and
`--dap` modes for diagnostics, completion, signatures, hover and debugging.
[SampleMigration.md](SampleMigration.md) records the sample and command coverage.

Memory management, reference-counted containers and cycle collection remain VM
services. Static typing does not require manual allocation or deletion in scripts.
