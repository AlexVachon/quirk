# Quirk (.qk) Language Reference

**Extension:** `.qk` (`.quirk` also works)  
**Runtime:** LLVM JIT, or a native binary

Quirk is a compiled, statically-typed language with Python-like syntax.
It has structs with inheritance, first-class functions, sum types and
generics, and async tasks. Its standard library covers files and
processes, HTTP, a web framework, SQLite, and windows with UI widgets. It
compiles to native code through LLVM and uses the Boehm GC for memory.

More documentation:

- [INSTALL.md](INSTALL.md): every platform, the `.deb`, Windows, building from source.
- [COMMANDS.md](COMMANDS.md): the `quirk` command line.
- [STDLIB.md](STDLIB.md): the standard library. The API reference generated
  from its docstrings is in [docs/stdlib/](quirk-compiler/docs/stdlib/index.md).
- [PACKAGES.md](PACKAGES.md): projects, dependencies and publishing.
- [CHANGELOG.md](quirk-compiler/CHANGELOG.md): what changed in each release.

---

## Install

Linux (x86_64) and macOS (Apple Silicon), one command:

```bash
curl -fsSL https://raw.githubusercontent.com/AlexVachon/quirk/main/install.sh | sh
```

It installs everything Quirk needs: the system libraries (LLVM 14, the
Boehm GC, OpenSSL, SDL2 and the tools for `quirk -o`, with apt or
Homebrew; sudo asks for your password), the compiler and standard library
in `~/.quirk/`, and the two lines in your shell profile. Then open a new
terminal:

```bash
quirk --version
```

Debian / Ubuntu also have a `.deb` with each release, other platforms and
source builds: see [INSTALL.md](INSTALL.md).

**On Windows**: run `QuirkSetup-<version>.exe` from the latest [release](https://github.com/AlexVachon/quirk/releases) (no admin needed; native Windows support is experimental) — see [INSTALL.md → Windows (native)](INSTALL.md#windows-native). Or use WSL: `wsl --install -d Ubuntu`, then the command above inside Ubuntu — see [INSTALL.md → Windows (WSL)](INSTALL.md#windows-wsl).

---

## Table of Contents

1. [Quick Start](#1-quick-start)
2. [Variables & Types](#2-variables--types)
3. [Primitive Types](#3-primitive-types)
4. [Collections](#4-collections)
5. [Control Flow](#5-control-flow)
6. [Functions](#6-functions)
7. [Lambdas](#7-lambdas)
8. [Structs](#8-structs)
9. [Enumerations](#9-enumerations)
10. [Pattern Matching](#10-pattern-matching)
11. [Error Handling](#11-error-handling)
12. [Optional Types & Null Safety](#12-optional-types--null-safety)
13. [String Interpolation](#13-string-interpolation)
14. [Type Casting & Where Clauses](#14-type-casting--where-clauses)
15. [Type Aliases & Union Types](#15-type-aliases--union-types)
16. [Imports & Modules](#16-imports--modules)
17. [Context Managers](#17-context-managers)
18. [Comprehensions](#18-comprehensions)
19. [Operators](#19-operators)
20. [Standard Library](#20-standard-library)
21. [Tools](#21-tools)
22. [Tagged Unions & Sum Types](#22-tagged-unions--sum-types) — *v3.0.0+*
23. [Generic Types](#23-generic-types) — *v3.0.0+*
24. [Canonical `Option` & `Result`](#24-canonical-option--result) — *v3.0.0+*

---

## 1. Quick Start

```quirk
// Hello, World!
print("Hello, World!")
print("Quirk", 7, true)            // Quirk 7 true
print("a", "b", sep=", ", end="!\n")  // a, b!

// Variables
name := "Quirk"
version := 2

// Function
define greet(name: String) -> String {
    return "Welcome to ${name}!"
}

print(greet("Quirk"))
```

```bash
quirk hello.qk
```

> **See it in a real app:** [`examples/todo_cli/`](examples/todo_cli/)
> shows tagged unions, `Option`/`Result`, match narrowing, and
> generics together in one ~140-line file.

---

## 2. Variables & Types

### Declaration

```quirk
x := 42              // Type-inferred (Int)
name: String = "Alex" // Explicit type annotation
const PI := 3.14159  // Immutable constant
```

### Reassignment

```quirk
x := 5
x = 10   // Update existing variable
```

### Multiple Assignment

```quirk
x, y, z := 0         // Assign 0 to all three
a, b := (10, 20)     // Tuple destructuring
```

---

## 3. Primitive Types

### Int

64-bit signed integer (-9223372036854775808 to 9223372036854775807).
`+`, `-` and `*` are checked: a result outside that range throws a
`RuntimeError` (`integer overflow: 9223372036854775807 + 1 exceeds Int
range`) instead of wrapping around. Use `Double` for larger magnitudes.
An extern that binds to a C `int` can declare its parameters and
return as `Int32`; they type-check as `Int` and convert at the call.

```quirk
n := 42
print(n.abs())        // 42
print(n.is_even())    // true
print(n.is_odd())     // false
print(n.pow(2))       // 1764
print(n.to_float())   // 42.0
print(n.str())        // "42"
total := Int.parse("123")
```

Literals can have `_` between digits, and hex and binary forms:

```quirk
million := 1_000_000
mask := 0xff          // 255
flags := 0b101        // 5
```

`/` on two Ints drops the remainder: `10 / 4` is `2` and `-7 / 2` is `-3`.
Make one side a Double for a fractional result (`10.0 / 4` is `2.5`). `%`
is the remainder.

To convert a value, call its type:

```quirk
print(Int("42") + 1)     // 43
print(Int(3.9))          // 3
print(Double("1.5"))     // 1.5
print(String(42) + "!")  // 42!
```

### Double

64-bit floating-point number.

```quirk
pi := 3.14159
print(pi.ceil())      // 4
print(pi.floor())     // 3
print(pi.round())     // 3
print(pi.abs())       // 3.14159
print(pi.sqrt())      // 1.7724...
print(pi.to_int())    // 3
print(pi.str())       // "3.14159"
val := Double.parse("3.14")
```

### Bool

```quirk
flag := true
flag2 := false
print(flag.str())     // "true"
b := Bool.parse("false")
```

### String

```quirk
s := "Hello, World!"
print(s.length())          // 13
print(s.upper())           // "HELLO, WORLD!"
print(s.lower())           // "hello, world!"
print(s.title())           // "Hello, World!"
print(s.trim())            // Remove surrounding whitespace
print(s.contains("World")) // true
print(s.startswith("Hello"))  // true
print(s.endswith("!"))     // true
print(s.find("World"))     // 7
print(s.count("l"))        // 3
print(s.replace("l", "L")) // "HeLLo, WorLd!"
print(s.split(", "))       // ["Hello", "World!"]
print("-".join(["a","b","c"])) // "a-b-c"
print(s.reverse())         // "!dlroW ,olleH"
print(s.repeat(2))         // "Hello, World!Hello, World!"
print(s.substring(0, 5))   // "Hello"
print(s[0:5])              // "Hello" (slice)

// Padding & alignment
print(s.zfill(20))
print(s.ljust(20, " "))
print(s.rjust(20, " "))
print(s.center(20, " "))

// Type conversion
print(s.to_int())    // Parse as Int (throws ValueError on failure)
print(s.to_float())  // Parse as Double
print(s.to_bool())   // Parse as Bool

// Character iteration
for ch in s {
    print(ch)
}

// String formatting
print("Hello {0}, you are {1}!".format("Alice", 30))
print("Pi is approximately {pi%.4f}".format(pi = 3.14159))

// Levenshtein distance
print("kitten".distance("sitting"))  // 3
```

Strings are UTF-8. `length()`, indexing and slices count characters, not
bytes. `s.bytes()` gives the exact bytes (see [Bytes](#bytes)) and
`s.codes()` the character codes.

Escapes are `\n`, `\t`, `\\`, `\"` and Unicode: `\u00e9`, `\u{1F600}` and
`\U0001F600`. A string can hold NUL bytes (`\u0000`).

```quirk
print("caf\u00e9 \u{1F600}")   // café 😀
print("é".length())            // 1
print("é".bytes().length())    // 2
print("é".codes())             // [233]
```

Building a string in a loop with `s = s + x` appends in place, so it
stays fast.

### Char

Single character (single-quoted literal).

```quirk
c := 'A'
print(c.is_upper())   // true
print(c.is_lower())   // false
print(c.is_digit())   // false
print(c.is_alpha())   // true
print(c.is_space())   // false
print(c.to_lower())   // 'a'
print(c.to_upper())   // 'A'
print(c.str())        // "A"
ch := Char.parse("X")
```

### Bytes

A mutable sequence of bytes, each an Int from 0 to 255, like Python's
`bytearray`. Use it for binary data: a network frame, a file format, a
hash.

```quirk
b := Bytes([0x81, 0x05])
b.extend("hello".bytes())
print(b.length())          // 7
print(b[0] & 0x0f)         // 1
print(b[2:].decode())      // hello
print(b.hex())             // 810568656c6c6f
zeros := Bytes(4)          // four zero bytes
```

`Bytes` also has `b[i] = v`, `+`, `*`, `==`, `in`, `find`, `startswith`
and `for x in b`.

---

## 4. Collections

### List

Dynamic ordered array.

```quirk
l := [1, 2, 3, 4, 5]
l.append(6)
val := l.pop()         // Remove and return last element
print(l[0])            // Index access
l[1] = 99             // Index assignment
print(l.length())      // Size
print(l.is_empty())    // false
l.clear()

// Functional methods
doubled := l.map(fn(x: Int) => x * 2)
evens   := l.filter(fn(x: Int) => x % 2 == 0)
sum     := l.reduce(0, fn(acc: Int, x: Int) => acc + x)
found   := l.find(fn(x: Int) => x > 3)
has_big := l.any(fn(x: Int) => x > 4)
all_pos := l.all(fn(x: Int) => x > 0)
l.each(fn(x: Int) => print(x))

// Comprehension
squares := [x * x for x in [1, 2, 3, 4, 5]]
evens   := [x for x in nums if x % 2 == 0]
```

### Map

Key-value store (String keys, Any values).

```quirk
m := {"name": "Alice", "age": 30}
m.put("city", "Paris")
print(m.get("name"))       // "Alice"
print(m["name"])           // "Alice" — throws KeyError if missing
print(m.has("age"))        // true
m.remove("age")
print(m.length())
print(m.is_empty())
m.clear()

// Iteration
m.each(fn(k: String, v: Any) => print("${k}: ${v}"))
m.each_key(fn(k: String) => print(k))
m.each_value(fn(v: Any) => print(v))

keys   := m.keys()
values := m.values()

// Membership test
print("name" in m)         // true
print("missing" in m)      // false

// Comprehension
upper_map := {k.upper(): v for k, v in m}
inverted  := {v: k for k, v in m}
```

### Set

Unordered collection of unique values.

```quirk
s := {1, 2, 3, 4, 5}
s.add(6)
s.remove(2)
print(s.size())            // 5
print(s.has(3))            // true
print(3 in s)              // true
print(s.is_empty())        // false
s.clear()

// Set operations
a := {1, 2, 3}
b := {2, 3, 4}
print(a.union(b))          // {1, 2, 3, 4}
print(a.intersection(b))   // {2, 3}
print(a.difference(b))     // {1}

// Import
from typing.collections use { Set }
```

### Queue

Double-ended queue (deque) with O(1) push/pop at both ends.

```quirk
from typing.collections use { Queue }

q := Queue()
q.push_back(10)
q.push_back(20)
q.push_front(0)
print(q.pop_front())       // 0
print(q.pop_back())        // 20
print(q.peek_front())      // 10
print(q.peek_back())       // 10
print(q.size())            // 1
print(q.is_empty())        // false
q.clear()
```

### Tuple

Fixed-size, heterogeneous, immutable sequence.

```quirk
t := (1, "hello", true)
single := (42,)            // Single-element (trailing comma required)
empty  := ()

print(t[0])                // 1 — index access
print(t.length())          // 3

// Destructuring
x, y := (10, 20)

// In loops
pairs := [(1, "one"), (2, "two"), (3, "three")]
for item in pairs {
    n, word := item
    print("${n} = ${word}")
}
```

### Element Types

A collection's type can say what it holds. The checker then knows the
type of each element in loops and calls.

```quirk
nums: List[Int] = [3, 1, 2]
nums.sort()
scores: Map[String, Int] = {"alice": 3}
```

Map keys are always Strings.

---

## 5. Control Flow

### If / Elif / Else

```quirk
if x > 0 {
    print("positive")
} elif x < 0 {
    print("negative")
} else {
    print("zero")
}
```

### Conditional Expression

```quirk
label := x > 2 ? "big" : "small"
```

### While

```quirk
i := 0
while i < 10 {
    print(i)
    i = i + 1
}
```

### For (iteration)

```quirk
// Over a list
for item in [1, 2, 3] {
    print(item)
}

// Over a string (character iteration)
for ch in "hello" {
    print(ch)
}

// Over a range: 0, 1, 2 (the end is left out)
for i in 0..3 {
    print(i)
}

// Over a map (key iteration)
m := {"a": 1, "b": 2}
for key in m {
    print("${key}: ${m[key]}")
}

// Over a map's keys and values together
for (k, v) in m {
    print(k, v)
}

// Over a set
s := {10, 20, 30}
for val in s {
    print(val)
}

// Over a tuple
t := (1, "hello", true)
for elem in t {
    print(elem)
}

// A typed loop variable: the items of an untyped list (a `List` field,
// JSON) as what they are, their methods and fields known. It's the same
// as `row: Map = item` at the top of the body (not checked at run time).
rows: List = json.loads(text)
for row: Map in rows {
    print(row.keys())
}
for k: String, v: Int in m {
    print(k.upper(), v + 1)
}
```

### Break & Continue

```quirk
for i in [1, 2, 3, 4, 5] {
    if i == 3 { break }
    if i == 2 { continue }
    print(i)
}
```

---

## 6. Functions

### Definition

```quirk
define add(a: Int, b: Int) -> Int {
    return a + b
}

// No return type (void)
define greet(name: String) {
    print("Hello, ${name}!")
}
```

### Default Parameters

```quirk
define connect(host: String, port: Int = 8080, ssl: Bool = false) -> void {
    print("Connecting to ${host}:${port} (ssl=${ssl})")
}

connect("example.com")
connect("example.com", port = 443, ssl = true)
```

### Named Arguments

```quirk
define func(url: String, timeout: Int = 30, ssl: Bool = false) -> void { }

func(timeout = 60, url = "https://example.com", ssl = true)
```

### Variadic Functions

```quirk
define log(prefix: String, sep: String = " ", ...parts) -> void {
    result := prefix
    for p in parts {
        result = result + sep + p
    }
    print(result)
}

log("Items:", " | ", "apple", "banana", "cherry")
log(prefix = ">>", "hello", "world")

// A list spread into the variadic parameter
words := ["apple", "banana"]
log("Items:", " | ", ...words)
```

### Multiple Return Values

```quirk
define split_name(full: String) -> Tuple {
    parts := full.split(" ")
    return parts[0], parts[1]
}

first, last := split_name("Ada Lovelace")
```

### Where Clause (Preconditions)

```quirk
define divide(a: Int, b: Int) -> Double where b != 0 {
    return a as Double / b as Double
}

define clamp_positive(x: Int) -> Int where x >= 0 {
    return x
}
```

### Recursion

```quirk
define factorial(n: Int) -> Int {
    if n <= 1 { return 1 }
    return n * factorial(n - 1)
}
```

### Async Functions

Calling an `async define` function starts it as a **task** and returns a
`Task` at once; `await` waits for it and gives its result — or re-raises
the exception it ended with. `await [t1, t2, …]` waits for all of them and
returns their results in order.

```quirk
use net.http

async define fetch(url: String) -> String {
    return http.get(url).text
}

define main() -> void {
    a := fetch("https://example.com/a")     // both start right away
    b := fetch("https://example.com/b")
    print(await a)
    pages := await [fetch("https://example.com/c"), fetch("https://example.com/d")]
}
```

Tasks take turns: one runs at a time, and it lets the others run while it
waits — in `await`, `sys.sleep`, or network I/O. So two tasks never touch
the same variable at the same moment, and slow I/O in one doesn't hold up
the rest (`net.server` handles each connection as a task). `await` works
anywhere, not only inside `async` functions. A task that fails and is never
awaited is reported when `main` returns.

A task also has three methods: `t.done()` (finished yet?), `t.wait(ms)`
(wait at most `ms` milliseconds; true if it finished — `await` it for the
result) and `t.cancel()`, which asks it to stop: the task gets a
`CancelledError` at its next `sys.sleep`, `await` or `wait` (a sleep in
progress is cut short), and can catch it to clean up.

```quirk
async define worker() {
    try {
        while true { poll(); sys.sleep(1000) }
    } catch (e: CancelledError) {
        print("stopping")
    }
}

w := worker()
if not w.wait(5000) { w.cancel() }      // a five-second timeout
```

Struct methods can be `async define` too (`async define fetch(self, url: String) -> String`),
and so can generic and variadic functions (`async define first[T](xs: List[T]) -> T`,
`async define total(...nums: List) -> Int`). `cancel()` also interrupts a task
blocked in socket I/O (`recv`, `accept`, `connect`, `send`).

---

## 7. Lambdas

Anonymous functions that can capture variables from their surrounding scope.

```quirk
// Basic lambda
square := fn(x: Int) => x * x
print(square(5))   // 25

// Multi-line lambda body
process := fn(x: Int) {
    if x > 0 {
        print("positive: ${x}")
    }
}

// Closures (capture outer variable)
factor := 3
multiply := fn(x: Int) => x * factor

// Used with higher-order functions
nums := [1, 2, 3, 4, 5]
nums.map(fn(x: Int) => x * 2)
nums.filter(fn(x: Int) => x % 2 == 0)
nums.each(fn(x: Int) => print(x))
nums.reduce(0, fn(acc: Int, x: Int) => acc + x)

// Lambda as Callable type
f: Callable = fn(x: Int, y: Int) => x + y

// Variadic lambda
variadic := fn(...args: List) {
    for a in args { print(a) }
}
variadic(1, 2, 3)
```

A lambda reads the variables it captures. To change one, declare it
`nonlocal`:

```quirk
define main() -> void {
    count := 0
    inc := fn() {
        nonlocal count
        count = count + 1
    }
    inc()
    inc()
    print(count)   // 2
}
```

---

## 8. Structs

Quirk's object model uses structs — value types with methods and inheritance.

### Basic Struct

```quirk
struct Point {
    x: Int
    y: Int

    define __init(self, x: Int, y: Int) -> void {
        self.x = x
        self.y = y
    }

    define distance_from_origin(self) -> Double {
        return (self.x * self.x + self.y * self.y).to_float().sqrt()
    }

    define __str(self) -> String {
        return "(${self.x}, ${self.y})"
    }
}

p := Point(3, 4)
print(p.distance_from_origin())  // 5.0
print(p)                         // "(3, 4)"
```

### Inheritance

```quirk
struct Animal {
    name: String
    sound: String

    define __init(self, name: String, sound: String) -> void {
        self.name = name
        self.sound = sound
    }

    define speak(self) -> String {
        return "${self.name} says ${self.sound}"
    }
}

struct Dog: Animal {
    breed: String

    define __init(self, name: String, breed: String) -> void {
        super().__init(name, "Woof")
        self.breed = breed
    }

    define describe(self) -> String {
        return super().speak() + " (${self.breed})"
    }
}

d := Dog("Rex", "Labrador")
print(d.describe())   // "Rex says Woof (Labrador)"
```

### Special Methods

| Method | Purpose |
|--------|---------|
| `__init(self, ...)` | Constructor |
| `__del(self)` | Destructor / cleanup |
| `__str(self) -> String` | String representation (`print`) |
| `__repr(self) -> String` | Detailed representation |
| `__eq(self, other) -> Bool` | Equality (`==`); `__ne` for `!=` |
| `__lt`, `__le`, `__gt`, `__ge` | Comparisons (`<` `<=` `>` `>=`) |
| `__add`, `__sub`, `__mul`, `__div`, `__mod` | Arithmetic (`+` `-` `*` `/` `%`) |
| `__iter(self)` | Iteration support (`for x in obj`) |
| `__get(self, index)` | Index read (`obj[i]`) |
| `__set(self, index, value)` | Index write (`obj[i] = v`) |
| `__enter(self) -> Self` | Context manager entry (`with`) |
| `__exit(self) -> void` | Context manager exit (`with`) |

Python's spelling with a trailing `__` (`__add__`, `__eq__`) works too.

```quirk
struct Money {
    cents: Int

    define __init(self, cents: Int) -> void {
        self.cents = cents
    }

    define __add(self, other: Money) -> Money {
        return Money(self.cents + other.cents)
    }

    define __lt(self, other: Money) -> Bool {
        return self.cents < other.cents
    }
}

total := Money(150) + Money(275)
print(total.cents)               // 425
print(Money(1) < Money(2))       // true
```

### Extend (Add Methods to Existing Types)

```quirk
extend String {
    define shout(self) -> String {
        return self.upper() + "!!!"
    }
}

print("hello".shout())  // "HELLO!!!"
```

### Docstrings

```quirk
---
Represents a 2D point in space.
@param x: X coordinate
@param y: Y coordinate
---
struct Point {
    x: Int
    y: Int
    ...
}
```

---

## 9. Enumerations

```quirk
enum Color {
    Red
    Green
    Blue
}

enum Direction {
    North
    South
    East
    West
}

c := Color.Green

if c == Color.Red {
    print("It's red!")
}

match c {
    case Color.Red   => print("red")
    case Color.Green => print("green")
    case Color.Blue  => print("blue")
}
```

### Backed Enums

Each variant of a backed enum has a String or Int value. Calling the enum
with a value gives its variant, and `.value()` gives the value back. A
value no variant has throws a `ValueError`.

```quirk
enum Level(String) {
    Low = "low"
    High = "high"
}

enum Status(Int) {
    Ok = 200
    Missing = 404
}

lv := Level("high")              // Level.High
print(lv.value())                // high
print(Status(404) == Status.Missing)   // true
print(Status.Ok.value())         // 200
```

---

## 10. Pattern Matching

### Value Match

```quirk
match x {
    case 1        => print("one")
    case 2, 3     => print("two or three")
    case 4 {
        doubled := x * 2
        print("four, doubled: ${doubled}")
    }
    case _        => print("other")  // wildcard
}
```

### String Match

```quirk
match lang {
    case "Python" => print("snake")
    case "Quirk"  => print("quirky!")
    case _        => print("unknown")
}
```

### Bool Match

```quirk
match flag {
    case true  => print("yes")
    case false => print("no")
}
```

### Enum Match

```quirk
match color {
    case Color.Red   => print("red")
    case Color.Green => print("green")
    case Color.Blue  => print("blue")
}
```

### Type Match

Match on the runtime type of a value. Useful for `Any`-typed parameters.

```quirk
define describe(x) {
    match x {
        case Int => { print("integer: ${x}") }
        case String => { print("string: ${x}") }
        case List => { print("list with items") }
        case _ => { print("something else") }
    }
}

describe(42)         // "integer: 42"
describe("hello")    // "string: hello"
```

### Type Match with Binding

```quirk
match x {
    case Int as n => { print("Int value: ${n}") }
    case String as s => { print("String: ${s}") }
}
```

### Union Type Match

```quirk
match x {
    case Int | Float => { print("numeric") }
    case String => { print("text") }
    case _ => { }
}
```

---

## 11. Error Handling

### Throw

```quirk
throw ValueError("bad value")
throw TypeError("wrong type")
throw RuntimeError("something failed")
```

### Try / Catch / Finally

```quirk
try {
    throw ValueError("oops")
} catch (e: ValueError) {
    print("Caught: " + e.message)
} catch (e: Exception) {
    print("Generic: " + e.message)
} finally {
    print("Always runs")
}
```

### Anonymous Catch (no binding)

```quirk
try {
    risky()
} catch (ZeroDivisionError) {
    print("Division by zero")
}

// Multiple types in one catch
try {
    risky()
} catch (NullError, RuntimeError) {
    print("Null or runtime error")
}
```

### Bare Re-raise

```quirk
try {
    throw ValueError("root cause")
} catch (e: ValueError) {
    print("Logging error...")
    throw  // Re-raises the same exception
}
```

### Exception Chaining

```quirk
try {
    throw ValueError("root cause")
} catch (e: ValueError) {
    throw RuntimeError("higher-level error") from e
}
```

### Assert

`assert` throws an `AssertionError` unless its condition holds. When the
condition is a comparison, the message shows both sides:

```quirk
assert total == 10
// AssertionError: assert total == 10 failed: left is 9, right is 10

assert user.name == "ann", "wrong user"
// AssertionError: wrong user (assert user.name == "ann": left is bob, right is ann)
```

In a `*_test.qk` file it's the simplest way to write a test (see
[`quirk test`](COMMANDS.md#quirk-test)).

### Automatic Exceptions

```quirk
// IndexError — list/string out of bounds
items := [1, 2, 3]
_ := items[99]    // Throws IndexError

// KeyError — missing map key
m := {"x": 1}
_ := m["missing"] // Throws KeyError

// ZeroDivisionError
_ := 10 / 0      // Throws ZeroDivisionError
```

### Built-in Exception Hierarchy

```
Exception
├── TypeError
├── ValueError
│   ├── IndexError
│   └── KeyError
├── IOError
│   └── FileNotFoundError
├── RuntimeError
│   ├── NotImplementedError
│   └── NullError
├── SocketError
├── ZeroDivisionError
├── AssertionError
└── WhereConditionError
```

---

## 12. Optional Types & Null Safety

### Optional Declaration

```quirk
name: String? = null    // Nullable
name: String? = "Alex"  // Non-null
```

### Null Coalesce (`??`)

```quirk
a: String? = null
print(a ?? "default")       // "default"

print(a ?? b ?? c ?? "none")  // First non-null, or "none"
```

### Safe Call (`?.`)

```quirk
s: String? = "hello"
print(s?.upper() ?? "(null)")   // "HELLO"

n: String? = null
print(n?.upper() ?? "(null)")   // "(null)"
```

### Null Check (`?`)

```quirk
p: String? = "present"
q: String? = null

if p? { print("has value") }
if not q? { print("is null") }
print(p?)   // true
print(q?)   // false
```

### Optional Parameters

```quirk
define greet(name: String?) -> String {
    return "Hello, " + (name ?? "stranger") + "!"
}
```

---

## 13. String Interpolation

```quirk
name := "Quirk"
version := 2

// Simple interpolation
print("Hello ${name}!")              // "Hello Quirk!"
print("Version: ${version}")         // "Version: 2"

// Expression interpolation
print("Sum: ${1 + 2 + 3}")           // "Sum: 6"

// Format specifier (printf-style)
pi := 3.14159265
print("Pi = ${pi % .4f}")            // "Pi = 3.1416"
print("Hex: ${255 % x}")             // "Hex: ff"

// Block interpolation
user := "Alice"
age := 30
print("${user} is ${age} years old")
```

---

## 14. Type Casting & Where Clauses

### Casting with `as`

```quirk
i: Int = 7
d := i as Double       // 7.0

pi := 3.14
n := pi as Int         // 3 (truncated)

flag := 1 as Bool      // true
flag2 := 0 as Bool     // false

c := 65 as Char        // 'A'
ci := c as Int         // 65
```

### Where Clauses

Preconditions that are checked at call time and throw `WhereConditionError` on violation.

```quirk
define divide(a: Int, b: Int) -> Double where b != 0 {
    return a as Double / b as Double
}

define sqrt_positive(x: Double) -> Double where x >= 0.0 {
    return x.sqrt()
}

try {
    divide(10, 0)
} catch (e: WhereConditionError) {
    print("Precondition failed: " + e.message)
}
```

---

## 15. Type Aliases & Union Types

### Type Aliases

```quirk
type Name = String
type Number = Int
type ID = Int

define greet(n: Name) -> String {
    return "Hello, " + n + "!"
}
```

### Union Types

```quirk
// In function parameters
define process(val: Int | String) -> void {
    print("Got a value")
}

process(42)
process("hello")

// In variables (via Any)
type NumberOrText = Int | String
```

---

## 16. Imports & Modules

### Import Entire Module

```quirk
use io
use sys
use encoding.json
use net.http
```

### Selective Import

```quirk
from typing.collections use { List, Map }
from typing.collections use { Set, Queue }
from typing.exceptions use { ValueError, KeyError }
from io.file use { File }
from encoding.json use { json }
from math.vectors use { Vector2, Vector3 }
```

### Relative Imports

```quirk
from .utils use { helper }
from .models use { User, Post }
```

### Module Alias

```quirk
from .greet_lib as greet

greet.greet("Alice")
greet.shout("hello")
```

---

## 17. Context Managers

Any struct implementing `__enter` and `__exit` can be used in a `with` block. The resource is automatically cleaned up when the block exits.

```quirk
with File("data.txt", "w") as f {
    f.write("Hello!\n")
    f.write("Goodbye!\n")
}   // f.close() called automatically

with File("data.txt", "r") as f {
    content := f.read()
    print(content)
}
```

### Custom Context Manager

```quirk
struct Timer {
    define __enter(self) -> Self {
        print("Starting timer")
        return self
    }
    define __exit(self) -> void {
        print("Timer stopped")
    }
}

with Timer() as t {
    // ... timed work ...
}
```

---

## 18. Comprehensions

### List Comprehension

```quirk
squares := [x * x for x in [1, 2, 3, 4, 5]]
// [1, 4, 9, 16, 25]

evens := [x for x in [1, 2, 3, 4, 5] if x % 2 == 0]
// [2, 4]

upper_names := [name.upper() for name in ["alice", "bob"]]
// ["ALICE", "BOB"]
```

### Map Comprehension

```quirk
m := {"a": 1, "b": 2, "c": 3}

upper_keys := {k.upper(): v for k, v in m}
// {"A": 1, "B": 2, "C": 3}

inverted := {v: k for k, v in m}
// {1: "a", 2: "b", 3: "c"}

// Just the keys (Set comprehension-style)
keys_set := {k for k in m}
```

---

## 19. Operators

| Category | Operators |
|----------|-----------|
| Arithmetic | `+` `-` `*` `/` `%` (`2.pow(10)` for powers) |
| Bitwise | `&` `\|` `^` `~` `<<` `>>` |
| Comparison | `==` `!=` `<` `<=` `>` `>=` |
| Logical | `and` `or` `not` |
| Assignment | `:=` (declare) `=` (assign) `+=` `-=` `*=` `/=` `%=` |
| Conditional | `cond ? a : b` |
| Null safety | `??` `?.` `?` |
| Membership | `in` `not in` |
| Type check | `is` |
| Type cast | `as` |
| Ellipsis | `...` (variadic spread) |
| String | `+` (concat) `[start:end]` (slice) |

### Bitwise operators

```quirk
print(6 & 3)      // 2
print(6 | 3)      // 7
print(6 ^ 3)      // 5
print(~6)         // -7
print(1 << 4)     // 16
print(256 >> 2)   // 64
```

### `is` operator (type check)

```quirk
x := 42
print(x is Int)       // true
print(x is String)    // false

name := "Quirk"
print(name is String) // true

// A struct is its own type and each of its parents' (and interfaces)
d := Dog("Rex", "Labrador")
print(d is Dog)       // true
print(d is Animal)    // true
```

---

## 20. Standard Library

Every module ships with the compiler, so there's nothing to install.
Import one with `use fs` or `from fs use { join }`. [STDLIB.md](STDLIB.md)
and the [generated API reference](quirk-compiler/docs/stdlib/index.md)
describe them.

| Module | What it does |
|--------|--------------|
| `typing` | The built-in types (always imported) |
| `io` | `File`, readers and writers |
| `fs` | Files and folders: read, write, list, walk, glob, temp files, copy, trash |
| `sys` | Arguments, environment, exit, sleep, stdout / stderr |
| `process` | Run programs: wait for their output, or talk to them over pipes |
| `pty` | Run a program in a pseudo-terminal |
| `time`, `datetime` | Clocks, formatting, dates and calendar arithmetic |
| `math`, `random`, `statistics` | Maths, vectors, random numbers, summary statistics |
| `regex` | Regular expressions |
| `encoding` | `json`, `hex`, `base64` |
| `toml`, `csv` | TOML and CSV files |
| `crypto`, `uuid` | Hashes, HMAC, password hashing, random bytes, UUIDs |
| `url` | Parse URLs, percent-encoding, query strings |
| `net` | Sockets, an HTTP client (`net.http`) and server (`net.server`) |
| `web` | Web apps and HTTP APIs, Express-style |
| `live` | Interactive web pages in Quirk and HTML, run on the server |
| `html` | Build HTML from Quirk |
| `sqlite` | SQLite databases (built into Quirk) |
| `window` | Windows you draw in: shapes, text, images, keyboard and mouse |
| `ui` | Widgets for `window`: buttons, text fields, lists, trees, menus, tabs, themes |
| `console`, `prompt`, `argparse` | Coloured output, interactive prompts, command-line arguments |
| `itertools` | Iteration helpers |
| `test` | Assertions for `quirk test` |
| `debug` | Breakpoints in your code |
| `lsp`, `ls` | The Language Server Protocol, and the Quirk language server |

### Typing (Core Types)

| Module | Types |
|--------|-------|
| `typing` | `Int`, `Double`, `Bool`, `Char`, `String`, `Any` |
| `typing.collections` | `List`, `Map`, `Set`, `Queue`, `Tuple` |
| `typing.exceptions` | All exception classes |
| `typing.serializable` | `ISerializable` interface |

### I/O

```quirk
use io

with io.File("output.txt", "w") as f {
    f.write("Hello!\n")
}

with io.File("input.txt", "r") as f {
    content := f.read()
    line := f.read_line()
}

// stderr
use sys
stderr := sys.stderr()
stderr.write("Error message\n")
```

### JSON

```quirk
use encoding.json

// Encode
m := {"name": "Alice", "age": 30}
print(json.dumps(m))   // {"name":"Alice","age":30}

// Decode
data: Map = json.loads("{\"key\":\"value\"}")
print(data.get("key")) // "value"

// File I/O
with io.File("config.json", "w") as f { json.dump(m, f) }
with io.File("config.json", "r") as f { loaded: Map = json.load(f) }
```

### HTTP

```quirk
use net.http

resp := http.get("https://example.com")
if resp.ok {
    print(resp.status_code)
    print(resp.text)
    print(resp.headers.get("Content-Type"))
}

resp2 := http.post("https://api.example.com/data", "body=content")
```

### Networking (Sockets)

```quirk
from net use { Socket }

server := Socket()
server.bind("0.0.0.0", 8080)
server.listen(5)

with server.accept() as client {
    data := client.recv(1024)
    client.send("HTTP/1.1 200 OK\r\n\r\nHello!")
}
```

### Math / Vectors

```quirk
from math.vectors use { Vector2, Vector3 }

v := Vector2(3.0, 4.0)
print(v)
```

---

## 21. Tools

### Running

```bash
quirk program.qk                  # compile and run it (JIT)
quirk run                         # run the project: quirk.toml's `entry`, else src/index.qk
quirk run --watch program.qk      # run it again on every save
quirk eval "print(1 + 2)"         # a one-liner
quirk repl                        # an interactive shell
quirk --debug program.qk          # step through it under the (qdb) debugger
quirk -o app program.qk           # compile to a native binary
quirk --release -o app program.qk # the same, optimised (-O2)
quirk --emit-ir program.qk        # print the LLVM IR (--emit-ast: the AST)
```

### Checking

`quirk check program.qk` type-checks a file without running it. It
reports every error at once, each with a code: `quirk explain Q0209` says
what one means. `quirk fmt` reformats source to the canonical style, and
`quirk doc` prints the docstrings and signatures in a file or folder.

### Testing

`quirk test` runs every `define test_*()` in the `*_test.qk` files under
`tests/` (or the current folder). Each test runs on its own, with
`setup()` and `teardown()` around it if the file has them.

```quirk
// tests/math_test.qk
use test

define test_add() -> void {
    test.assert_eq(1 + 1, 2)
    assert 2 > 1, "math works"
}
```

```bash
quirk test                # every test
quirk test -k add         # the tests whose name contains "add"
quirk test -j 4           # four files at a time
quirk test --watch        # again on every save
```

### Editor Support

`quirk lsp` is the Quirk language server. An editor runs it and gets
errors as you type, hover, go to definition, completion, signature help,
references, rename, inlay hints and quick fixes. The VS Code extension is
in [quirk-vscode/](quirk-vscode/).

### Building Apps

`quirk bundle app.qk -o dist` makes a folder to deploy: the app as a
native binary, the runtime next to it, and the files a web or live app
reads. `--docker` adds a Dockerfile. `--name "My App" --icon logo.png
--windowed` makes a desktop app, with its icon and no console window.

`quirk build`, with no file, does the same from a `[build]` section in
`quirk.toml`:

```toml
[build]
name = "My App"
icon = "assets/logo.png"
windowed = true
include = ["assets"]
embed = true          # build the included files into the program
```

### Projects and Packages

`quirk new my-app` makes a project (`--web` for a web app, `--live` for
live pages) and `quirk install <package>` adds a dependency. See
[PACKAGES.md](PACKAGES.md) for projects and publishing, and
[COMMANDS.md](COMMANDS.md) for every command.

### Building the Compiler

```bash
cd quirk-compiler
make -j$(nproc)
```

The compiler outputs to `bin/quirk`. The runtime shared library is built at `bin/runtime.so`.

---

## Comments

```quirk
// Single-line comment

---
Multi-line docstring comment.
Used for function and struct documentation.

@param name: The name to greet
@returns String
---
define greet(name: String) -> String {
    return "Hello, " + name + "!"
}
```

---

## Complete Example

```quirk
from typing.collections use { Set }
from typing.exceptions use { ValueError }
from encoding.json use { json }

// Type alias
type Score = Int

// Struct with inheritance
struct Person {
    name: String
    age: Int

    define __init(self, name: String, age: Int) -> void {
        self.name = name
        self.age = age
    }

    define __str(self) -> String {
        return "${self.name} (${self.age})"
    }

    define is_adult(self) -> Bool {
        return self.age >= 18
    }
}

struct Employee: Person {
    role: String

    define __init(self, name: String, age: Int, role: String) -> void {
        super().__init(name, age)
        self.role = role
    }

    define __str(self) -> String {
        return super().__str() + " - ${self.role}"
    }
}

// Function with default params and where clause
define grade(score: Score, max: Score = 100) -> String where max > 0 {
    pct := score as Double / max as Double * 100.0
    match pct as Int / 10 {
        case 10, 9 => return "A"
        case 8     => return "B"
        case 7     => return "C"
        case 6     => return "D"
        case _     => return "F"
    }
}

// Main logic
employees := [
    Employee("Alice", 30, "Engineer"),
    Employee("Bob", 17, "Intern"),
    Employee("Carol", 25, "Manager"),
]

scores: Map = {"Alice": 92, "Bob": 67, "Carol": 85}

for emp in employees {
    name := emp.name
    score: Score = scores.get(name) as Int
    g := grade(score)

    if emp.is_adult() {
        print("${emp} — Grade: ${g}")
    } else {
        print("${emp} (minor) — Grade: ${g}")
    }
}

// Set operations
passed := {name for name, score in scores if score >= 70}
print("Passed: ${passed.size()} employees")

// Error handling
try {
    result := grade(50, 0)   // Violates where clause
} catch (e: WhereConditionError) {
    print("Error: ${e.message}")
}
```

---

## 22. Tagged Unions & Sum Types

*Available since v3.0.0.*

Tagged unions let you express "one of N named variants, each
carrying its own typed payload":

```quirk
type Result = Ok(value: Int) | Err(msg: String)

r1 := Ok(42)
r2 := Err("bad input")

print(r1.value)   // 42
print(r2.msg)     // "bad input"
```

### Declaring

```quirk
// Each variant: `Name(field: Type, …)`. Zero-payload variants use `()`.
type LoadStatus = Pending() | Loaded(data: String) | Failed(err: String)
```

The `()` on zero-payload variants disambiguates from the existing
type-union syntax (`type T = Int | String`) — the latter says
"either of these existing types"; the former says "a brand-new
variant constructor with no fields".

### Matching

```quirk
define describe(r: Result) -> String {
    match r {
        case Ok  as o => return "got ${o.value}"
        case Err as e => return "error: ${e.msg}"
    }
    return "unknown"
}
```

The `as v` binding **narrows** `v` to the matched variant —
`o: Ok`, `e: Err` — so `o.value` GEPs against the right struct
layout. Without `as`, the arm's body still runs but you can't
access payload fields.

### Exhaustiveness check

The compiler warns when a `match` on a tagged-union scrutinee
misses one or more variants (and no `_` wildcard is present):

```
[WARNING] non-exhaustive match on 'Result' — missing variant: Err.
          Add an arm or a `_` wildcard.
```

Warning, not error — partial matches keep compiling, but the
missed case surfaces at compile time.

### Per-variant methods

Add behaviour to individual variants with `extend`:

```quirk
extend Ok  { define is_ok(self) -> Bool { return true } }
extend Err { define is_ok(self) -> Bool { return false } }

print(Ok(1).is_ok())     // true
print(Err("x").is_ok())  // false
```

### How it lowers

Each variant is a regular struct that inherits from the union.
`Ok` and `Err` both have an `__type_id` field at offset 0, and
`match` dispatches via a direct `__type_id` comparison. This means
the whole sum-type machinery reuses the existing vtable
infrastructure — no separate runtime, no boxing on construction.

---

## 23. Generic Types

*Available since v3.0.0.*

Add type parameters to structs and tagged unions with `[T, U, ...]`:

```quirk
struct Box[T] {
    value: T
    define __init(self, value: T) -> void { self.value = value }
    define triple(self) -> T { return self.value * 3 }
}

a := Box(42)             // Box[Int]   — T inferred from arg
b := Box("hello")        // Box[String] — same code, different T

print(a.triple())        // 126
print(b.value)           // "hello"
```

### Generic functions

```quirk
define identity[T](x: T) -> T { return x }

print(identity(42))       // 42
print(identity("hello"))  // "hello"
```

### Substitution at use sites

When you annotate a binding with a concrete type, the compiler
substitutes the parameters at member access:

```quirk
define double_it(b: Box[Int]) -> Int {
    return b.value * 2      // Sema knows b.value: Int (not T)
}
```

### Generic tagged unions

```quirk
type Option[T]    = Some(value: T) | None()
type Result[T, E] = Ok(value: T)   | Err(error: E)
```

The variant payloads pick up the type parameters in scope:
`Some(value: T)` means the value field has whatever type the
caller instantiates `T` to.

### Constraints

```quirk
struct Stack[T] where T: Primitive {
    items: List[T]
    // ...
}

define filter[T](items: List[T], pred: Callable) -> List[T] where T: Comparable {
    // ...
}
```

### Specialization (monomorphization)

*Since v6.0.0.* Each concrete instantiation gets its own compiled copy
of the struct and its methods. `Box(42)` builds a `Box[Int]` whose
`value` is a real `Int` field, not a boxed pointer, and generic
functions are specialized per call site the same way. Type arguments
come from annotations (`b: Box[Int]`) or are inferred from the
arguments:

```quirk
a := Box(42)
print(type(a))           // Box[Int]
p := Pair("age", 30)     // Pair[String, Int]
print(type(p.swap()))    // Pair[Int, String]
w := wrap(1.5)           // define wrap[T](x: T) -> Box[T]: Box[Double]
```

Methods are specialized when first used, the way C++ instantiates
template members, so `Box(true)` is fine even if `Box` has a `triple()`
(`value * 3`) that only works for numbers. Because every *used*
specialization is type-checked with its concrete types, mistakes
surface at compile time:

```quirk
define takes(b: Box[Int]) -> Int { return b.value }
takes(Box("oops"))       // Q0200: expected 'Box[Int]' but got 'Box[String]'
```

When the arguments don't pin `T` down (`Box(null)`, or an `Any` value),
the call uses the *untyped* generic, where fields hold any value.

**Plain `Box` means the untyped generic.** A `b: Box` parameter or
binding no longer accepts a `Box[Int]`, because their layouts differ.
Write the type arguments, or make the function generic:

```quirk
define total(b: Box[Int]) -> Int { ... }       // one instantiation
define unwrap[T](b: Box[T]) -> T { ... }       // any instantiation
```

A specialized value stored in a `List`/`Map` and read back through a
plain `Box` annotation throws a `TypeError` naming the right type
(`annotate the binding as Box[Int]`) rather than misreading the fields.

Generic types declared with `extern` methods (runtime-backed) and
tagged unions (`Option[T]`, `Result[T, E]`) still use the untyped
representation.

---

## 24. Canonical `Option` & `Result`

*Available since v3.0.0.* Ships in the `typing` package starting v1.1.0.

The two most common sum-type shapes are pre-defined and importable:

```quirk
from typing use { Option, Some, None, Result, Ok, Err }

define lookup(k: String) -> Option {
    if cached.has_key(k) {
        return Some(cached.get(k))
    }
    return None()
}

define parse_int(s: String) -> Result {
    if not s.is_numeric() {
        return Err("not numeric: ${s}")
    }
    return Ok(s.to_int())
}
```

### Helper methods

Methods live on the **union type** (not the variants) because that's
the shape callers actually hold:

```quirk
opt := lookup("name")

print(opt.is_some())              // true / false
print(opt.is_none())
print(opt.unwrap_or("default"))   // returns value if Some, else "default"

r := parse_int(input)
print(r.is_ok())
print(r.is_err())
print(r.unwrap_or(0))
```

### When to use which

- `Option[T]` — "value or absence." `null` is a special case;
  prefer `Option` when downstream code branches on "did I get
  something."
- `Result[T, E]` — "success or named error." Use when the error
  case carries information you want callers to handle, vs. an
  unrecoverable failure (use `throw` for that).

The canonical declarations live in the `typing` package; users
roll their own variants when they need richer error payloads:

```quirk
type LoadResult = Ok(rows: List, took_ms: Int)
                | Pending(progress: Double)
                | Failed(stage: String, err: Exception)
```
