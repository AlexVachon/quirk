# Quirk Standard Library

Every module shipped with the compiler. Already importable — no install
needed. To see methods on a builtin type (`String`, `List`, `Map`, etc.),
peek at [`packages/typing/`](quirk-compiler/packages/typing/).

> **Full API reference** generated from in-source docstrings:
> [`docs/stdlib/index.md`](quirk-compiler/docs/stdlib/index.md) — a page per
> package, every documented function and type. Regenerate with `make docs`
> after editing any `---` docstring block.

## Quick reference

| Module | What it does |
|--------|--------------|
| [`typing`](#typing) | Built-in types (auto-imported as the prelude) |
| [`console`](#console) | Colored logging, prompts, progress |
| [`math`](#math) | Trig, exponentials, random |
| [`fs`](#fs) | File and directory I/O |
| [`io`](#io) | `File` struct and reader/writer abstractions |
| [`time`](#time) | Now, formatting, durations, calendar arithmetic |
| [`regex`](#regex) | POSIX-style pattern matching |
| [`csv`](#csv) | Parse / write delimited records |
| [`encoding`](#encoding) | `json`, `hex`, `base64` |
| [`net`](#net) | Sockets + `net.http` client |
| [`crypto`](#crypto) | Hashes, HMAC, UUID, random bytes |
| [`url`](#url) | Parse URLs, percent-encode/decode, query strings |
| [`argparse`](#argparse) | CLI argument parser |
| [`sys`](#sys) | Process: argv, env, exit, sleep, system() |
| [`test`](#test) | Unit-test runner + assertions |
| [`datetime`](#datetime) | Dates and times: make, parse, format, calendar helpers |
| [`random`](#random) | Seeded random numbers, choice, shuffle, sample |
| [`statistics`](#statistics) | Mean, median, variance, quantiles |
| [`itertools`](#itertools) | zip, chain, groupby, unique, enumerate, … |
| [`uuid`](#uuid) | Version 4 UUIDs |
| [`toml`](#toml) | Parse TOML into a `Map` |
| [`html`](#html) | Build HTML from functions, escaped |
| [`process`](#process) | Run programs, pipe to and from them |
| [`pty`](#pty) | Programs in a pseudo-terminal |
| [`prompt`](#prompt) | Interactive questions: input, confirm, select |
| [`debug`](#debug) | `breakpoint()` |
| [`sqlite`](#sqlite) | SQLite databases (built in, nothing to install) |
| [`web`](#web) | HTTP server framework: routes, middleware, templates |
| [`live`](#live) | Server-rendered live pages, no JavaScript to write |
| [`window`](#window) | A window to draw in, with keyboard and mouse events |
| [`ui`](#ui) | Desktop widgets on top of `window` |
| [`lsp`, `ls`](#lsp-ls) | Language Server Protocol; the Quirk language server |

---

## `typing`

The prelude — every Quirk source file gets these for free. You don't write `use typing`.

**Primitives**: `Int`, `Double`, `Bool`, `String`
**Collections**: `List`, `Map`, `Set`, `Queue`, `Tuple`
**Exceptions**: `Exception`, `TypeError`, `ValueError`, `IndexError`, `KeyError`, `IOError`, `RuntimeError`, …
**Interfaces**: `Printable`, `Comparable`, `Hashable`, `Iterable`, `Iterator`, `Primitive`, `Representable`
**Sum types** *(v3.0.0+)*: `Option[T]`, `Some`, `None`, `Result[T, E]`, `Ok`, `Err`
**Other**: `Callable` (function values), `File` (file handles)

```quirk
nums := [1, 2, 3]
print(nums.length())            // 3
print(nums.map(fn(x) => x * 2)) // [2, 4, 6]

m := {"a": 1, "b": 2}
for (k, v) in m { print(k, "=", v) }
```

**Sum types** (v3.0.0+ — must `from typing use { … }` explicitly):

```quirk
from typing use { Option, Some, None, Result, Ok, Err }

define find(name: String) -> Option {
    if known.has_key(name) { return Some(known.get(name)) }
    return None()
}

match find("alice") {
    case Some as s => print("got ${s.value}")
    case None      => print("not found")
}
print(find("bob").unwrap_or("default"))
```

`Option` ships `is_some` / `is_none` / `unwrap_or`; `Result` ships
`is_ok` / `is_err`. See [README §24](README.md#24-canonical-option--result)
for the canonical patterns.

See [`packages/typing/`](quirk-compiler/packages/typing/) for every method.

---

## `console`

```quirk
use console
```

| Function | Purpose |
|----------|---------|
| `log(...args)` | Print to stdout |
| `info(...args)` / `warn(...args)` / `error(...args)` | Same, with cyan / yellow / red tint |
| `debug(...args)` | Dim print to stderr (toggleable via `console.set_debug`) |
| `success(...args)` / `green` / `red` / `yellow` / `blue` | Pre-tinted variants |
| `put(s)` | Write `s` to stdout without a newline |
| `confirm(prompt) -> Bool` | Y/N prompt |
| `input(prompt) -> String` | Read a line |
| `password(prompt) -> String` | Read a line without echoing |
| `read_key() -> Int` | One keypress (raw mode) |
| `select(prompt, options)` | Interactive menu |
| `assert(cond, msg)` | Print + exit if `cond` is false |
| `beep()` | Terminal bell |
| `group(label) / group_end()` | Indent nested logs |
| `time(label) / time_end(label)` | Measure elapsed time |
| `progress(current, total)` | Single-line progress bar |
| `clear_line()` / `size() -> (rows, cols)` | Terminal helpers |

```quirk
use console
define main() -> void {
    console.info("Starting…")
    name := console.input("Your name: ")
    console.success("Hi, " + name + "!")
    if console.confirm("Continue?") { console.green("ok") }
}
```

---

## `math`

```quirk
use math
```

| Function | |
|----------|--|
| `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2` | Trig (radians) |
| `sinh`, `cosh`, `tanh` | Hyperbolic |
| `sqrt`, `cbrt`, `pow(base, exp)`, `exp(x)`, `log`, `log10`, `log2` | Powers / logs |
| `floor`, `ceil`, `round`, `trunc`, `abs` | Rounding |
| `random() -> Double` | 0.0 .. 1.0 |
| `random_int(min, max) -> Int` | inclusive |
| `random_seed(n)` | Seed the xorshift PRNG |
| `pi`, `e`, `tau`, `inf`, `nan` | Constants |

```quirk
use math
define main() -> void {
    print(math.sqrt(2.0))               // 1.41421356
    print(math.sin(math.pi / 2.0))      // 1.0
    print(math.random_int(1, 6))        // dice roll
}
```

---

## `fs`

```quirk
use fs
```

| Function | Purpose |
|----------|---------|
| `exists(path) -> Bool` | |
| `is_file(path) -> Bool` / `is_dir(path) -> Bool` | |
| `size(path) -> Int` / `mtime(path) -> Int` | Bytes / epoch seconds |
| `mkdir(path, parents=false)` | `parents=true` ≈ `mkdir -p` |
| `rmdir(path)` | Empty dir only |
| `remove(path)` / `remove_all(path)` | File / recursive |
| `list_dir(path) -> List` | Entry names |
| `read(path) -> String` / `write(path, content)` | Bulk file I/O |
| `read_lines(path) -> List` | Lines without trailing `\n` |
| `copy(src, dst)` / `move(src, dst)` | |
| `cwd() -> String` / `chdir(path)` | |
| `join(parts)` / `dirname(p)` / `basename(p)` / `extension(p)` | Path manipulation |

```quirk
use fs
define main() -> void {
    if not fs.exists("data") { fs.mkdir("data") }
    fs.write("data/hello.txt", "world\n")
    for line in fs.read_lines("data/hello.txt") { print(line) }
}
```

---

## `io`

```quirk
from io use { File }
```

`File` is the underlying reader/writer used by `fs`, but exposes a streaming API for cases where you don't want to slurp the whole file:

```quirk
from io use { File }
define main() -> void {
    f := File.open("big.log", "r")
    for line in f { print(line) }
    f.close()
}
```

| Method | Purpose |
|--------|---------|
| `File.open(path, mode) -> File` | `mode`: `"r"`, `"w"`, `"a"`, `"r+"`, … |
| `f.read() -> String` | Whole content |
| `f.read_line() -> String` | One line; empty at EOF |
| `f.write(s)` / `f.writeln(s)` | |
| `f.close()` | (deferred via `with` block too) |
| `for line in f { … }` | Line iteration |

---

## `time`

```quirk
use time
```

| Function | |
|----------|--|
| `now() -> DateTime` | UTC now |
| `unix_now() -> Int` | Seconds since epoch |
| `monotonic_ms() -> Int` | Monotonic, for timing |
| `DateTime(epoch, utc=true)` | Construct from epoch |
| `dt.year() / .month() / .day() / .hour() / .minute() / .second() / .weekday()` | Components |
| `dt.format(fmt) -> String` | strftime-style |
| `dt.add_days(n)`, `.add_hours(n)`, … | Calendar arithmetic |
| `time.sleep_ms(ms)` | Block |

```quirk
use time
define main() -> void {
    t := time.now()
    print(t.format("%Y-%m-%d %H:%M"))
}
```

---

## `regex`

```quirk
use regex
```

POSIX extended regex (`grep -E`).

| Method | |
|--------|--|
| `regex.compile(pat, flags="") -> Regex` | `flags`: `i` (icase), `m` (multiline) |
| `r.test(s) -> Bool` | Any match? |
| `r.match(s) -> Match` | First match (or null) |
| `r.find_all(s) -> List` | Every match |
| `r.replace_all(s, repl) -> String` | |
| `r.split(s) -> List` | |
| `match.group(idx)` / `.start()` / `.end()` | Capture access |

```quirk
use regex
define main() -> void {
    r := regex.compile("(\\w+)@(\\w+\\.\\w+)")
    if r.test("contact alex@example.com") { print("found") }
    for m in r.find_all("a@b.c d@e.f") { print(m.group(0)) }
}
```

---

## `csv`

```quirk
use csv
```

| Function | |
|----------|--|
| `parse(text, delim=",") -> List` | Each row a `List` of fields |
| `parse_dicts(text, delim=",") -> List` | Each row a `Map` (first row = headers) |
| `write(records, delim=",") -> String` / `write_dicts(records, delim=",")` | |
| `read_file(path, delim=",") -> List` | Convenience |
| `write_file(path, records, delim=",")` | |

```quirk
use csv
define main() -> void {
    rows := csv.parse_dicts("name,age\nAlice,30\nBob,25")
    for r in rows { print(r.get("name"), r.get("age")) }
}
```

---

## `encoding`

```quirk
use encoding.json
use encoding.hex
use encoding.base64
```

**`encoding.json`** — JSON parser + serializer:

| Function | |
|----------|--|
| `json.parse(s) -> Any` | Returns `JsonMap` / `JsonList` / primitives |
| `json.dumps(val) -> String` | Stringify |
| `json.load(file) -> Any` / `json.dump(val, file)` | Stream variants |

```quirk
use encoding.json
define main() -> void {
    data := json.parse('{"name": "Alex", "age": 30}')
    print(data.get("name"))
    print(json.dumps({"x": 1, "y": [1, 2, 3]}))
}
```

**`encoding.hex`**: `hex.encode(s) -> String`, `hex.decode(s) -> String`
**`encoding.base64`**: `base64.encode(s)`, `base64.decode(s)`

---

## `net`

```quirk
use net.http
```

HTTP client (via libcurl underneath):

| Function | |
|----------|--|
| `http.get(url, headers={}) -> Response` | |
| `http.post(url, body, headers={}) -> Response` | |
| `http.put / .patch / .delete / .head` | Same shape |
| `http.request(method, url, body, headers)` | Generic |
| `resp.status -> Int` / `resp.body -> String` / `resp.headers -> Map` | |

```quirk
use net.http
define main() -> void {
    r := http.get("https://httpbin.org/get")
    print(r.status, r.body)
}
```

**Raw sockets** (lower level): `net.socket()`, `bind`, `listen`, `accept`, `connect`, `send`, `recv`, `close`. Build your own server here.

---

## `crypto`

```quirk
use crypto
```

| Function | |
|----------|--|
| `crypto.md5(s)` / `.sha1` / `.sha256` / `.sha512` | Hex digest |
| `crypto.hmac_sha256(key, msg)` | |
| `crypto.random_hex(n)` | `n` random bytes, hex-encoded |
| `crypto.uuid()` | RFC 4122 v4 |

```quirk
use crypto
define main() -> void {
    print(crypto.sha256("hello"))     // 2cf24dba…
    print(crypto.uuid())              // 7b8a4c…
}
```

---

## `url`

```quirk
use url
```

| Function | |
|----------|--|
| `url.quote(s) -> String` / `url.unquote(s) -> String` | Percent encode/decode |
| `url.unquote_form(s)` | `+` → space variant (HTML forms) |
| `url.parse_query(q) -> Map` | `?a=1&b=2` → `{a:"1", b:"2"}` |
| `url.build_query(m) -> String` | inverse |
| `url.parse(u) -> URL` | scheme, host, port, path, query, fragment |

```quirk
use url
define main() -> void {
    print(url.quote("Hello, world!"))    // Hello%2C%20world%21
    q := url.parse_query("name=alex&age=30")
    print(q.get("name"))
}
```

---

## `argparse`

```quirk
use argparse
```

| Function | |
|----------|--|
| `argparse.parser(name, description) -> Parser` | |
| `p.positional(name)` / `p.option(name, short, default)` / `p.flag(name, short)` | Declare |
| `p.parse(argv) -> Map` | Returns name → value |
| `argparse.flag(args, name) -> Bool` / `.get(args, name)` | Reader helpers |

```quirk
use argparse
define main() -> void {
    p := argparse.parser("greet", "Say hello")
    p.positional("name")
    p.flag("loud", "l")
    args := p.parse(sys.argv())
    msg := "Hello, " + args.get("name")
    if argparse.flag(args, "loud") { msg = msg.upper() }
    print(msg)
}
```

---

## `sys`

```quirk
use sys
```

| Function | |
|----------|--|
| `sys.argv() -> List` | Script arguments |
| `sys.getenv(name) -> String` | "" if unset |
| `sys.exit(code)` | |
| `sys.sleep(ms)` | |
| `sys.system(cmd) -> Int` | Shell out (exit code) |
| `sys.run(cmd) -> String` | Shell out, return stdout |
| `sys.platform() -> String` | `"linux"`, `"darwin"`, … |

```quirk
use sys
define main() -> void {
    for arg in sys.argv() { print(arg) }
    home := sys.getenv("HOME")
    if home == "" { sys.exit(1) }
}
```

---

## `test`

Assertions for `quirk test`. In a `*_test.qk` file, every
`define test_*()` is a test; `quirk test` runs each one separately and
reports it (see [COMMANDS.md](COMMANDS.md#quirk-test)). The built-in
`assert x == y` statement covers most checks; these helpers add
approximate comparison, expected exceptions and containment.

```quirk
// tests/math_test.qk
use test

define test_addition() -> void {
    test.assert_eq(2 + 2, 4)
}

define test_parse_rejects_text() -> void {
    test.assert_throws(fn() { Int.parse("x") }, "ValueError")
}
```

| Function | |
|----------|--|
| `test.assert_eq(actual, expected, msg = "")` | Equal by value (collections by contents) |
| `test.assert_ne(actual, expected, msg = "")` | |
| `test.assert_true(cond, msg = "")` / `assert_false(cond, msg = "")` | |
| `test.assert_approx(actual, expected, tolerance = 0.0001, msg = "")` | Doubles |
| `test.assert_throws(fn, type = "", msg = "")` | `fn` must throw (an exception of `type`, if given) |
| `test.assert_contains(haystack, needle, msg = "")` | Substring or list element |
| `TestCase(name, fn)` + `test.run_all(cases) -> Int` | Run a list of cases from your own `main()`; returns the failure count |

---

## `datetime`

```quirk
use datetime

d := datetime.make(2026, 12, 23, 9, 30)      // local time; utc_make for UTC
print(d.iso())                               // 2026-12-23T09:30:00-05:00
print(d.format("%Y-%m-%d %H:%M"))            // 2026-12-23 09:30
later := d.add_seconds(3600)
print(later.diff_seconds(d))                 // 3600
print(datetime.day_name(d))                  // Wednesday
print(datetime.days_in_month(2026, 2))       // 28
parsed := datetime.from_iso("2026-01-02T03:04:05")
```

| Function | |
|----------|--|
| `now()`, `utc_now()`, `today()`, `tomorrow()`, `yesterday()` | |
| `make(y, m, d, hour = 0, minute = 0, second = 0)`, `utc_make(...)` | |
| `from_unix(epoch)`, `utc_from_unix(epoch)`, `from_iso(s)` | |
| `is_leap(year)`, `days_in_month(year, month)`, `month_name(month)` | |
| `day_name(dt)`, `is_weekend(dt)` | |
| `start_of_day(dt)`, `start_of_week(dt)`, `start_of_month(dt)` | |
| `dt.iso()`, `dt.format(fmt)`, `dt.add_seconds(n)`, `dt.diff_seconds(other)` | `fmt` is strftime's |

For durations and sleeping, see [`time`](#time).

---

## `random`

```quirk
use random

random.seed(42)                       // the same numbers every run
print(random.randint(1, 6))           // 1 to 6, both ends included
print(random.choice(["red", "green"]))
hand := random.sample([1, 2, 3, 4], 2)
```

| Function | |
|----------|--|
| `seed(n)` | |
| `random() -> Double` | 0.0 up to (not including) 1.0 |
| `randint(lo, hi)`, `uniform(lo, hi)`, `bool()` | |
| `choice(items)`, `shuffle(items)`, `sample(items, k)` | |

Not for passwords or keys — use [`crypto`](#crypto) for those.

---

## `statistics`

```quirk
use statistics

xs := [2, 4, 4, 4, 5, 5, 7, 9]
print(statistics.mean(xs))            // 5.0
print(statistics.median(xs))          // 4.5
print(statistics.pstdev(xs))          // 2.0
print(statistics.quantile(xs, 0.5))   // 4.5
```

`mean`, `median`, `median_low`, `median_high`, `mode`, `variance` /
`pvariance` (sample / population), `stdev` / `pstdev`, `min_val`,
`max_val`, `quantile(items, q)`.

---

## `itertools`

```quirk
use itertools

print(itertools.zip([1, 2], ["a", "b"]))           // [(1, a), (2, b)]
print(itertools.chain([1], [2, 3]))                // [1, 2, 3]
print(itertools.unique([1, 1, 2]))                 // [1, 2]
print(itertools.take_while(fn(x) => x < 3, [1, 2, 3, 1]))   // [1, 2]
by_len := itertools.groupby(fn(w) => String(w.length()), ["a", "bb", "c"])
// {"1": [a, c], "2": [bb]} — the key function returns a String (Map keys are)
for pair in itertools.enumerate(["x", "y"], start=1) { print(pair) }   // (1, x) (2, y)
```

Also `range_list`, `repeat`, `cycle`, `partition` (a tuple of matches and
the rest) and `drop_while`. `map` / `filter` / `reduce` are methods on
`List` itself.

---

## `uuid`

```quirk
use uuid

id := uuid.v4()               // "1b4e28ba-2fa1-41d2-883f-0016d3cca427"
print(uuid.is_valid(id))      // true
print(uuid.nil())             // 00000000-0000-0000-0000-000000000000
```

---

## `toml`

```quirk
use toml

cfg := toml.parse("""
name = "app"
[server]
port = 8080
tags = ["a", "b"]
""")
print(cfg["name"])            // app
server: Map = cfg["server"]
print(server["port"])         // 8080
```

`toml.parse(text) -> Map`: tables are Maps, arrays Lists. A mistake throws
with its line number.

---

## `html`

```quirk
from html use { div_a, h1, p, ul, li, class_, text }

page := div_a([class_("card")], [
    h1([text("Hello")]),
    p([text("Fish & chips <3")]),
    ul([li([text("one")]), li([text("two")])]),
])
print(page.render())
// <div class="card"><h1>Hello</h1><p>Fish &amp; chips &lt;3</p><ul>…</ul></div>
```

A function per tag takes a list of children; the `_a` form (`div_a`,
`p_a`, …) takes a list of attributes first (`class_`, `id`, `href`, `src`,
`attr(name, value)`, …). `text` escapes, `raw` doesn't. Tags whose names
are Quirk keywords or common words end in `_`: `html_`, `main_`, `input_`,
`select_`.

---

## `process`

```quirk
use process

r := process.run(["git", "status", "--short"])
if r.ok { print(r.stdout) } else { print("git failed: " + r.stderr) }

sorted := process.run(["sort"], input="b\na\nc\n").stdout     // "a\nb\nc\n"

p := process.spawn(["python3", "-u", "worker.py"])
p.write("job 1\n")
print(p.read_line())
p.close_stdin()
code := p.wait()
```

| | |
|--|--|
| `run(args, input = "", cwd = "", env = Map(), timeout_ms = -1, …) -> RunResult` | Wait for it: `ok`, `code`, `stdout`, `stderr`; `check()` throws if it failed |
| `output(args)` | Its stdout, trimmed; throws if it fails |
| `spawn(args, cwd = "", env = Map(), stdin = "pipe", …) -> Process` | Keep it running |
| `p.write`, `p.close_stdin`, `p.read`, `p.read_line`, `p.lines`, `p.read_err` | Pipes (blocking) |
| `p.read_now`, `p.read_err_now`, `p.output_ended` | Pipes, without waiting |
| `p.wait`, `p.wait_for(ms)`, `p.done`, `p.terminate`, `p.kill`, `p.communicate` | |

The arguments are a list — no shell, nothing to quote. A program that
isn't there throws a `ProcessError`.

---

## `pty`

```quirk
use pty

if pty.available() {
    t := pty.spawn(["sh", "-c", "echo from a terminal"], cols=80, rows=24)
    out := ""
    while not t.ended() { out = out + t.read(100) }
    t.close()
    print(out.trim())                 // from a terminal
}
```

A program in a pseudo-terminal: it sees a terminal (colors, line editing,
prompts), as in a terminal emulator. `pty.shell()` is the user's shell;
`t.write`, `t.resize`, `t.interrupt`, `t.wait`, `t.kill`. On Windows it
uses ConPTY.

---

## `prompt`

```quirk
use prompt

name := prompt.input("Name", default="world")
if prompt.confirm("Say hello?") {
    print("Hello, " + name)
}
color := prompt.select("Color", ["red", "green", "blue"])   // arrow keys
picked := prompt.multiselect("Toppings", ["cheese", "ham", "olives"])
secret := prompt.password("Token")                          // not echoed
```

Also `input_optional` (`String?`: `null` when left empty), `select_index`
and `select_obj(message, options, format)` to pick from structs.

---

## `debug`

```quirk
use debug

debug.breakpoint("before db write")
```

Stops the program there and asks for a debugger command on the terminal
(`p name` prints a variable, `n` steps, `c` continues). `quirk --debug
file.qk` steps through a program with no breakpoint in the code; see
[COMMANDS.md](COMMANDS.md#debugging).

---

## `sqlite`

SQLite is compiled into the runtime: nothing to install.

```quirk
use sqlite

db := sqlite.open("app.db")              // made if it isn't there; ":memory:" for none
db.script("""
    CREATE TABLE IF NOT EXISTS todos (
        id   INTEGER PRIMARY KEY,
        text TEXT NOT NULL,
        done INTEGER NOT NULL DEFAULT 0
    )
""")

id := db.insert("INSERT INTO todos (text) VALUES (?)", ["milk"])   // the new row's id
db.execute("UPDATE todos SET done = ? WHERE id = ?", [true, id])

for row in db.query("SELECT id, text FROM todos WHERE done = :done", {"done": false}) {
    print(row["text"])
}
left := db.value("SELECT count(*) FROM todos WHERE done = 0")
db.close()
```

| | |
|--|--|
| `execute(sql, params)`, `insert(sql, params)`, `execute_many(sql, rows)` | Parameters: a List for `?`, a Map for `:name` |
| `query(sql, params) -> List` of Maps, `query_one`, `value(sql, params, default)` | |
| `query_as(make, sql, params)` | Rows made into structs |
| `with db.transaction() { … }` | Commits at the end, rolls back if it throws |
| `migrate(steps)`, `schema_version()` | Schema changes, each run once |
| `tables()`, `columns(sql)`, `changes()`, `last_id()` | |

Errors are `sqlite.Error` (`is_constraint()`, `is_busy()`).

---

## `web`

An Express-style HTTP server.

```quirk
use web

app := web.App()
app.use(web.logger())
app.use(web.static("public"))

app.get("/", fn(req, res) { res.text("Hello") })

app.get("/users/:id", fn(req, res) {
    res.json({"id": req.params["id"]})
})

app.post("/users", fn(req, res) {
    user: Map = req.json()
    res.status(201).json(user)
})

app.listen(3000)          // http://localhost:3000
```

Routes for every method (`get`, `post`, `put`, `delete`, …) with
`:params`; middleware; `web.Router` mounted with `app.mount(prefix,
router)`; templates (`res.render("index.html", data)`, with `{{ }}` and
`{% if %}` / `{% for %}`); forms, JSON, cookies, sessions and logins;
`res.redirect`, `res.html`, server-sent events (`res.event_stream()`).
Run it with `quirk run --watch` to restart it on every save.
Full reference: [`docs/stdlib/web.md`](quirk-compiler/docs/stdlib/web.md).

---

## `live`

Pages written in Quirk only. The page lives on the server; a click calls
its method, and what changed is sent to the browser. There's no
JavaScript to write.

```quirk
use web
use live

struct CounterPage : live.Page {
    count: Int

    define on_load(self) -> void { self.count = 0 }     // when someone opens it
    define add(self, n: Int) -> void { self.count = self.count + n }

    define template(self) -> String {
        return r"""
            <h1>Count: {{ count }}</h1>
            <button @click="add(-1)">-1</button>
            <button @click="add(1)">+1</button>
            {% if count >= 10 %}<p>That's a lot!</p>{% end %}
        """
    }
}

router := live.Router()
router.add("/", CounterPage)
app := web.App()
app.mount("/", router)
app.listen(3000)
```

Components (`live.Component`, used as tags: `<PlusButton :step="1" />`),
`:params` in paths, form fields that follow a field (`<input model="draft">`), validation
(`rules()` with `live.required()`, `live.email()`, …), timers
(`self.every(ms, fn)`), messages between visitors (`live.publish` /
`subscribe`), notifications, logins (`self.login(user)`,
`live.require_login()`).
Full reference: [`docs/stdlib/live.md`](quirk-compiler/docs/stdlib/live.md).

---

## `window`

A window to draw in. It loads SDL2 when the program runs: install it
(`apt install libsdl2-2.0-0`, `brew install sdl2`; on Windows it ships
with Quirk).

```quirk
use window

w := window.open("Hello", 640, 480)
x := 0
while w.is_open() {
    for e in w.events() {
        if e.kind == "key_down" and e.key == "escape" { w.close() }
    }
    if not w.is_open() { break }
    w.clear(window.rgb(30, 30, 40))
    w.rect(x, 200, 80, 80, window.rgb(80, 160, 255))
    w.text("Hello from Quirk", 20, 20, window.white(), scale=2)
    w.present()
    x = (x + 4) % 640
    window.sleep(16)
}
```

Shapes (`rect`, `line`, `circle`, `point`), text with a built-in font or
TrueType fonts (`window.load_font`, with fallbacks for missing
characters), images, the clipboard, the mouse and keyboard, high-DPI
screens (sizes are logical pixels).
Full reference: [`docs/stdlib/window.md`](quirk-compiler/docs/stdlib/window.md).

---

## `ui`

Desktop widgets drawn with `window`.

```quirk
use ui

app := ui.App("Greeter", 360, 220)
name := ui.TextInput(placeholder="Your name")
greeting := ui.Label("")
app.root = ui.Column([
    ui.Label("What's your name?"),
    ui.Row([name, ui.Button("Greet", on_click=fn() { greeting.text = "Hello, " + name.text + "!" })]),
    greeting,
], padding=16)
app.run()
```

Layout (`Column`, `Row`, `SplitView`, `ScrollView`, `Tabs`), inputs
(`TextInput`, `TextArea`, `Checkbox`, `RadioGroup`, `Slider`, `Dropdown`,
`DatePicker`, `ColorPicker`), lists, trees and tables, menus and context
menus, toolbars, file dialogs, tooltips, themes, drag and
drop, screen readers. A widget of your own is a struct on `ui.Widget`
(`measure`, `place`, `draw`, `handle`).
Full reference: [`docs/stdlib/ui.md`](quirk-compiler/docs/stdlib/ui.md).

---

## `lsp`, `ls`

`lsp` speaks the Language Server Protocol — `lsp.Client` starts a server
and talks to it (an editor's side), `lsp.Connection` is a server's side.
`ls` is Quirk's own language server, written with it: `quirk lsp` runs it
(hover, go to definition, completion, references, rename, diagnostics).
See [README §21](README.md#21-tools).

---

## What's NOT in stdlib (yet)

Things you might reasonably expect that *aren't* shipped — these are third-party
territory:

- **YAML parser**
- **Databases other than SQLite** (PostgreSQL, MySQL drivers)
- **Markdown → HTML**
- **WebSocket client**

Browse the [registry](https://quirk-pkg.github.io/registry/) when you need
something like these, or write one and PR an entry.
