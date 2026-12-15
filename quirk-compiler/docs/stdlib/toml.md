# `toml` — API reference

> Generated from in-source `---` docstrings by
> [`tools/gen_stdlib_docs.py`](../../tools/gen_stdlib_docs.py).
> Do not hand-edit — re-run `make docs` to refresh.


## `toml/index.quirk`

### `struct StringResult`

Parsed string result paired with the index of the closing quote so
the caller can detect trailing junk.

### `struct KvResult`

Key + value extracted from a `key = value` line: a bare key, or a
quoted one ("b c" = 1).


### Module-level functions

#### `define _char(s: String, i: Int) -> String`

One character of `s` at byte offset `i`, returned as a length-1
String. Quirk's String API doesn't expose `char_at` today, so we
simulate via substring — same semantics, slightly more allocation
that the parser absorbs in its inner loops.

#### `define _index_outside_strings(hay: String, needle: String, start_idx: Int) -> Int`

Index of `needle` in `hay` starting from `start_idx`, or -1. Skips
occurrences inside double/single-quoted strings so a `#` inside
`"foo # bar"` doesn't get mistaken for a comment marker.

#### `define _strip_comment(line: String) -> String`

Strip a trailing `# ...` comment from a logical line, respecting
quoted strings.

#### `define _parse_string(line: String, start_idx: Int) -> StringResult`

Parse a string literal starting at `start_idx` in `line`. Supports
basic (`"..."` with escapes) and literal (`'...'`, no escapes) forms.
Raises ValueError on an unterminated string.

#### `define _is_digit(c: String) -> Bool`

True if `c` (a length-1 String) is an ASCII digit '0'..'9'. String
comparisons (`<=`, `>=`) are defined on the stdlib String type, so
this is a single comparison-pair on the host runtime.

#### `define _split_top(inner: String) -> List`

`inner` (an array's or inline table's inside) split at its top-level
commas: not inside a string, [ ] or { }.

#### `define _parse_value(raw: String) -> Any`

Parse a single value (right-hand side of `key = ...`). Handles
strings, integers, booleans, one-line arrays and inline tables.

#### `define _header_path(name: String, line_no: Int) -> List`

The parts of a header's name: `server.options` -> ["server", "options"]
(each trimmed, quotes taken off: `a."b.c"` -> ["a", "b.c"]).

#### `define _parent_table(root: Map, parts: List, line_no: Int) -> Map`

The table a header's parents name, from `root`: each part a table in the
one before (made when it's not there), or an array of tables' last entry.

#### `define parse(text: String) -> Map`

Parse a complete TOML document into a Map. Sections become nested
Maps (`[a.b]`: `b` inside `a`); `[[name]]` headers accumulate Lists of Maps under `name` in
the root.

Errors raise ValueError annotated with the offending line number.
