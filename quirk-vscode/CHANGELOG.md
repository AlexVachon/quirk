# Changelog — Quirk for VSCode

All notable changes to the extension land here. Versioning follows SemVer; minor bumps for new features, patches for fixes.

## [1.1.33] — 2026-12-01 — no hover in comments

- A word in a `//` comment, a `---` docstring or a string has no hover
  any more ("Every breakpoint: ..." no longer showed `debug.breakpoint`);
  code in a string's `${...}` still does.

## [1.1.32] — 2026-11-26 — typed loop variables

- `for row: Map in rows` and `for k: String, v: Int in m` (quirk 7.77.0):
  their loop variables are known (not flagged as unknown, go to definition
  finds them), and completion after `row.` lists the type's members.

## [1.1.31] — 2026-11-24 — no completion while naming or in comments

- No completion while you name a new declaration (`define _word_k|`,
  `struct Ru|`). Picking an existing function there pasted its `(args)` too:
  `define _word_kind(args)(args) -> void`.
- No completion inside a `//` comment: a comment ending in `"plain".` no
  longer lists String methods.

## [1.1.30] — 2026-11-24 — completion and Enter fixes

- Picking a struct from completion inserts just its name (`LanguageConfig`).
  It used to insert `LanguageConfig()`, wrong wherever a type goes
  (`-> LanguageConfig`, `c: LanguageConfig`). Where a type goes (after `->`,
  after a `:` annotation, in `List[...]`), no pick adds `()` or argument
  placeholders.
- Enter between `{` and `}` puts the cursor on an indented line and the `}` on
  the line below. Before, the `}` was indented along with the cursor:
  `define hello() -> void {` then `    }`.
- `return Config(a,` with the rest of its arguments on the next lines was
  faded as unreachable after the first line. Only `{` kept a return's value
  going; `(` and `[` do now too.

## [1.1.29] — 2026-11-23 — hover docs for window 1.11

- `Window.set_icon`.

## [1.1.28] — 2026-11-23 — hover docs for ui 1.16, window 1.10

- `TreeView.node_at`; a right-click selects the row (`TreeView`, `ListView`).
- `window.caps_lock()`, `Event.caps`.

## [1.1.27] — 2026-11-23 — hover docs for process 1.1, ui 1.14

- `Process.read_now` / `read_err_now` / `output_ended` / `close`;
  `Widget.tooltip_at`.

## [1.1.26] — 2026-11-22 — regex 1.0.1 docs

- Hover docs for `regex` 1.0.1: match positions are characters.

## [1.1.25] — 2026-11-22 — hover docs for ui 1.13

- `ui.Palette` and `ui.PaletteItem` (command palette / quick open).

## [1.1.24] — 2026-11-20 — hover docs for pty, window 1.9, ui 1.12, typing 1.19

- The new `pty` package; `window.open(borderless=)`, `Window.set_hit_areas`
  / `minimize` / `maximize` / `inset`; `ui.App(title_bar=)`, `TitleBar`,
  `App.every` / `after`, `TreeView(flat=)`; `String.code` / `codes`,
  `List.slice`.

## [1.1.23] — 2026-11-20 — hover docs for typing 1.18 and ui 1.11

- `String.find(sub, start)`, `List.insert` / `remove_at`; `ui.Tabs`
  `closable` / `on_close` / `close`, `Widget.takes_tab`, `App.redraw`.

## [1.1.22] — 2026-11-20 — hover docs for error pages

- Hover and completion know `live` 2.11 (`not_found`, `error_page`) and
  `web` 1.4 (`Router.on_not_found`, `Router.on_error`).

## [1.1.21] — 2026-11-20 — hover docs for web 1.3.1

- `app.listen`'s hover mentions `$QUIRK_HOST`.

## [1.1.20] — 2026-11-20 — hover docs for session stores

- Hover and completion know `web` 1.3 (`sqlite_store`, `memory_store`,
  `SessionStore`, the `store=` of `sessions`) and `live` 2.10.

## [1.1.19] — 2026-11-19 — hover docs for crypto 1.1

- Hover and completion know `crypto` 1.1: `hash_password`,
  `verify_password`, `needs_rehash`, `equal`.

## [1.1.18] — 2026-11-19 — hover docs for sqlite 1.1

- Hover and completion know `sqlite` 1.1: `query_as`, `query_one_as`,
  `migrate`, `schema_version`.

## [1.1.17] — 2026-11-19 — hover docs for form validation

- Hover and completion know `live` 2.9: `rules()`, `valid()`, `validate`,
  `error`, `set_error`, the rules (`live.required`, `min_length`, `email`,
  `between`, `pattern`, `check` …) and `<FieldError>`.

## [1.1.16] — 2026-11-19 — sqlite

- Hover and completion know the new `sqlite` package (`sqlite.open`,
  `Database`, `Transaction`, `sqlite.Error`).
- `__exit`'s hover: it also runs when the `with` block raises, and
  `__exit(self, error: Exception)` receives the exception.

## [1.1.15] — 2026-11-19 — hover docs for nested layouts

- Hover and completion know `live` 2.8 (`RouteGroup.group`: layouts
  inside layouts).

## [1.1.14] — 2026-11-19 — hover docs for scoped styles

- Hover and completion know `live` 2.7 (`<style scoped>` in component
  templates). The CSS inside a template's `<style>` is highlighted as CSS
  (the HTML grammar does it).

## [1.1.13] — 2026-11-18 — hover docs for live updates

- Hover and completion know `web` 1.2 (`res.event_stream()`, `EventStream`)
  and `live` 2.6 (`refresh`, `every`, `subscribe`, `on_message`,
  `live.publish`, `live.subscribers`).

## [1.1.12] — 2026-11-18 — hover docs for sessions and login

- Hover and completion know `web` 1.1 (`web.sessions`, `req.session()`,
  `web.login`, `web.logout`, `web.require_login`, `Session`) and `live` 2.5
  (`live.require_login`, `router.group(guard=)`, `self.login`,
  `self.user`, `self.session`).
- `f(secure=secure)` — a named argument whose value is a variable of the
  same name: the variable counts as used (it was "declared but never used").

## [1.1.11] — 2026-11-18 — constants stand out; Ctrl+click on imports

- **Constants have their own color**: `const PORT: Int = 3000` — its name
  where it's declared, and every use of it (`app.listen(PORT)`), also
  constants imported from another file (`from conf use { LIMIT }`). Shown
  as read-only variables (semantic highlighting), the constant color in
  VS Code's themes.
- **Ctrl+click on an import goes to the definition**:
  - in `from router use { router }`, the module path opens `router.qk` and
    the name in `{ }` goes to `router = Router()` in it (the same word —
    what was clicked decides);
  - module-level variables, constants and `type` aliases are found, not
    only structs and functions (it landed back on the import line);
  - imports without a leading dot (`from src.pages.counter use { … }`)
    resolve, as in the editor's checks since 1.1.9.
- Hover and completion know `live` 2.4: `live.Layout`, `router.group`,
  `notify`, `notification_defaults`.

## [1.1.10] — 2026-11-18 — module-level constants

- **`const PORT: Int = 3000` at the top of a file is a file global**: used
  in a function, it was "'PORT' is not defined", and its declaration
  "declared but never used". It also counts as one of the file's exports
  (`from main use { PORT }`).

## [1.1.9] — 2026-11-18 — imports without a leading dot

- **An app's own files import each other without a leading dot** (compiler
  7.44+): `from router use { router }`, `from src.pages.counter use {
  CounterPage }`. The editor said "Cannot resolve module 'router'" (and
  Ctrl+click went nowhere) though the compiler finds them: it now looks
  where the compiler does — next to the file, then each folder above it up
  to the project root, after packages and the stdlib.

## [1.1.8] — 2026-11-18 — errors follow the compiler

- **When the compiler changes, open files are checked again.** Reinstalling
  or rebuilding Quirk (or a new release) left every open file with the old
  compiler's errors until it was edited or saved — e.g. `type="success"`
  still marked as a syntax error after updating to a compiler that accepts
  it. The extension notices the compiler's file changing, asks it its
  version again and re-checks.
- **Quirk: Check Open Files Again** (command palette) does it by hand.

## [1.1.7] — 2026-11-18 — live templates

- **Templates are highlighted.** The HTML in a raw string (`r"""..."""`, what
  a `live` component's `template()` returns) is highlighted as HTML, with
  live's syntax on top: `{{ expr }}`, `{% if / for / end %}`, `@click=` /
  `:prop=` / `model=` attributes (their values as expressions) and
  `<Component />` tags.
- Raw strings (`r"..."`, `r"""..."""`, compiler 7.44) and triple-quoted
  strings (`"""..."""`) are recognised as strings — triple-quoted ones spanning
  lines, with `${}` highlighted; raw ones without interpolation or escapes.
- The editor's own checks know raw strings: no more "'r' is not defined"
  on `r"""..."""`, and names inside a raw string (`${price}`, template
  text) aren't taken for code.
- A string spanning lines after `return` (`return r"""` and a template) is
  part of the return: its lines aren't faded as unreachable code any more.
- Hover and completion know the `live` 2 API (Page, Component, Router,
  widgets, reflection helpers).

## [1.1.6] — 2026-11-16 — hover docs for the new window / ui API

- Hover and completion know the `window` / `ui` API added in compiler
  7.36–7.41 (32 entries): input methods (`Window.text_input_area`,
  `Window.simulate_text`, `Widget.composing`), font fallback
  (`Font.add_fallback`, `Font.covers`), right-to-left text
  (`window.is_rtl`, `window.has_rtl`, `Font.caret_x`, `Font.index_at`,
  `Font.selection`) and accessibility (`App.accessibility`,
  `App.announce`, `AccessNode`, `AccessEvent`, `Widget.access_*`,
  `Window.access_*`).

## [1.1.5] — 2026-11-16 — right owners in hovers

- **Hover and completion docs name the right type.** The stdlib index filed
  every method after the first undocumented struct under that struct —
  `Window.width` showed as `WindowError.width`, `List.append` as
  `ListIterator.append`, `ui.TextEdit` methods under `Theme` (256 entries).
  `List`'s own methods (`append`, `map`, `filter`...) were missing.
- `window.Window.scale()` (window 1.4.0, high DPI) is documented.

## [1.1.4] — 2026-11-13 — fewer false warnings, Ctrl+click in venvs

- **Ctrl+click goes to the venv's copy** of a package: a folder with
  just `main.qk` and a `.venv/` is a project root now (the search walked
  past it and opened the global `~/.quirk/packages` copy), and packages
  `quirk install`ed into a venv (`lib/quirk/site-packages`) are found —
  Ctrl+click on them went nowhere. Completion and diagnostics use the same
  search order as the compiler.
- **No more false warnings** for:
  - named arguments on a continuation line of a multi-line call
    (`scale=t.scale, font=t.font)`, `padding=36,`): "'scale' is declared
    but never used" / "'font' is not defined";
  - parameters after a default value with commas
    (`color: Int = window.rgb(76, 141, 255), on_change: ...`);
  - `async define` functions and their parameters;
  - `CancelledError`, and a module's types used bare after `use`
    (`catch (e: ProcessError)` after `use process`);
  - `extend Name { ... }`, and types shared by a package's files
    (`typing`'s `Option` / `Result`);
  - a method named like an imported module (`define json(self)`).
- Hovers for `ui` 1.6 and `window` 1.3 (fonts, Canvas, DatePicker, ...).

## [1.1.3] — 2026-11-10

- Updated stdlib hovers (compiler 7.24.0): `process.shell` on Windows.

## [1.1.2] — 2026-11-10

- The `print` hover and completion describe `print(a, b, sep=, end=)`
  (compiler 7.23.0 prints several values on one line).

## [1.1.1] — 2026-11-10

- Hovers and completions for `window` v1.1.0 (compiler 7.22.0): image
  formats, `Window.image`'s `src_x` / `src_y` / `src_w` / `src_h` /
  `alpha` options.

## [1.1.0] — 2026-11-10 — `ui`

- Hovers and completions for the new `ui` widget package (compiler
  7.21.0): `ui.App`, `Label`, `Button`, `Checkbox`, `TextInput`, `Slider`,
  `ListView`, `Column`, `Row`, `Panel`, `Spacer`, themes.

## [1.0.0] — 2026-11-10 — on Open VSX

The first stable release. From here, settings and command IDs only
change in a major version.

- **Published on [Open VSX](https://open-vsx.org/extension/quirk/quirk)**:
  Cursor, VSCodium, Windsurf, Gitpod and other Open VSX editors install
  (and update) Quirk from their Extensions sidebar. VS Code users keep
  installing the `.vsix` from GitHub Releases — the README has a one-line
  install / update command.
- **Quirk: Select Environment** (`quirk.selectEnvironment`) replaces
  "Select Interpreter": it picks the `QUIRK_HOME` or venv used by
  IntelliSense, Run and Debug. The old command ID still works, so existing
  keybindings keep working.
- Command titles are all `Quirk: …` ("Quirk: Debug File", "Quirk: Debug
  using launch.json").

Everything since 0.1: highlighting, hovers and completions for the whole
stdlib, compiler diagnostics with quick fixes, go-to-definition /
references / rename, `quirk fmt` formatting, the Testing panel, the qdb
debugger, `async` / `await`, and the `process`, `fs` and `window`
packages.

## [0.8.4] — 2026-11-10 — `window`

- Hovers and completions for the new `window` stdlib package (compiler
  7.20.0): `window.open`, `run`, colours, and the `Window` / `Event` /
  `Image` members.
- No more "declared but never used" warnings for function parameters — a
  callback often has to accept ones it ignores (`define frame(w,
  events)`). An unused `catch (e: T)` variable's warning now suggests
  `catch (T)`.
- `catch (e: module.Type)` gives `e` that type for hovers and completions.

## [0.8.3] — 2026-11-10 — new `fs` functions

- Hovers and completions for `fs` v1.2.0 (compiler 7.19.0): `walk`,
  `glob`, `matches`, `temp_dir`, `temp_file`, `copy`, `copy_tree`,
  `read_text`, `write_text`, `append_text`, `is_link`, `absolute`.

## [0.8.2] — 2026-11-09 — `process` hovers

- Hovers and completions for the new `process` stdlib package (compiler
  7.17.0): `process.run`, `shell`, `output`, `spawn` and the `Process` /
  `RunResult` members. The stdlib index also picks up `fs.remove_tree`,
  `CancelledError` and the other symbols added since 0.8.1.

## [0.8.1] — 2026-11-09 — Task completions

- `t.` on a task (compiler 7.13.0) completes `done()`, `wait(ms)` and
  `cancel()`.

## [0.8.0] — 2026-11-09 — `async` / `await`

- `async define` and `await` (compiler 7.12.0) are highlighted as
  keywords where they act as keywords (`async` before `define`, `await`
  before an expression), with hovers and completions.

## [0.7.0] — 2026-11-09 — tests in the Testing panel, `assert`

- **Quirk tests appear in VS Code's Testing panel** (compiler 7.10.0+).
  Every `*_test.qk` file is listed with its `define test_*()` functions;
  ▶ buttons in the gutter run one test, a file, or everything. Results
  show per test, with the test's output in Test Results, and a failure is
  marked at the failing line (from its traceback). Tests after one that
  crashed are marked skipped. A file with its own `main()` is one test.
- **`assert`** (compiler 7.11.0) is highlighted as a keyword at the start
  of a statement, has a hover and a completion; `console.assert(…)` is
  still a method.

## [0.6.1] — 2026-11-09 — test snippets

- `test` snippet: a `define test_…()` function for `quirk test`
  (compiler 7.10.0); `setup` snippet: `setup()` / `teardown()`.

## [0.6.0] — 2026-11-09 — quick fixes for compiler errors

Ctrl+. on a compiler error offers:

- **"Change to `name`"** for a misspelled variable, field or method —
  the compiler's own suggestions (`cuont` → `count`, `p.nmae` → `p.name`,
  `p.gret()` → `p.greet()`, `m.contains(k)` → `m.has(k)`). Members and
  methods need compiler 7.9.5.
- **Type mismatches** (Q0209 / Q0210): convert the value —
  `n: Int := "5".to_int()`, `return k.str()`,
  `(count + 1).str()` (parenthesised when needed) — or change the
  variable's declared type.
- "Remove unused declaration" is no longer offered on the first line of a
  multi-line `define` / `struct`, where it deleted only that line and
  left the body behind.

## [0.5.0] — 2026-11-06 — checks as you type, every error at once

- **Compiler checks follow your typing.** With compiler 7.9.4+ the
  extension sends the unsaved buffer to the compiler half a second after
  you stop typing, so errors and types update without saving. Older
  compilers keep checking on open and save.
- **Every error shows at once** (compiler 7.9.4+), and hover / completion
  types stay available while the file has errors.

## [0.4.0] — 2026-11-06 — compiler errors in the editor, compiler types, debugger lines

Needs compiler 7.9.3 for error codes and the new types; older compilers
still give the diagnostics.

- **The compiler's errors show as you work.** On open and save the
  extension runs `quirk --check --diagnostics-json`, so type errors the
  regex linter can't see — `cannot assign 'String' to 'n' of type 'Int'`
  (Q0209), wrong argument counts, unknown members — are underlined, with
  their code (`quirk explain Q0209`). Where the compiler reports a line,
  the extension's own lint for that line is dropped, so a mistake isn't
  flagged twice.
- **Hover and `.` completion use the compiler's types.** Variables,
  parameters and loop variables show what the compiler inferred, generic
  arguments included: `people: List[P]`, `p: P` inside
  `for p in people`, and `people[0].` completes `P`'s fields. The
  regex inference is the fallback (before the first save, or while the
  file has errors the compiler stops at).
- **Hover docs refreshed from the stdlib:** `Int` is a 64-bit integer,
  and the index no longer carries stale duplicate entries.
- **Debugger call stack shows the running line of every frame.** Callers
  pointed at their `define` line; they now point at the call.

## [0.3.0] — 2026-11-05 — `.qk` files

`.qk` is now the preferred Quirk extension (compiler 7.6.0); `.quirk`
keeps working. The extension opens `.qk` files as Quirk, and every
place that looks a module up by path — import completion, go-to
definition, hover, find references, rename, and the LSP — tries
`<name>.qk` before `<name>.quirk`.

Also fixed: import completion offered `csv.q` for a `csv.quirk` module
(it trimmed 3 characters off a 6-character extension).

## [0.2.23] — 2026-08-18 — module-level constants export + no "unused" on public API

Two related fixes, both surfaced while dogfooding `qcm` against the
export-check.

**Module-level `NAME := value` constants are now exported.** The
export scanner recognised `define`/`struct`/`enum`/`type`/
`interface`/re-exports, but not top-level constant bindings. A file
with

```quirk
DIM   := "\x1b[2m"
BOLD  := "\x1b[1m"
```

read as "no exports for those names", so downstream
`from .format use { DIM, BOLD }` false-warned even when the
compiler compiled it fine.

**Module-level names are no longer flagged "unused".** Public API
by shape — other files import them via `from .this use { X }`,
which this pass can't see. Was firing on the same DIM/BOLD
constants that also had the missing-export false-warning above,
which combined to a very confusing "declared but never used, and
if you use it we'll say it doesn't exist" pair of squiggles.

Both fixes are in `DiagnosticsProvider.ts`:

- `collectModuleExports` — new depth-tracked loop that adds
  brace-depth-0 `NAME := ...` / `NAME: T = ...` bindings.
- Pass-3 (unused warnings) — skips when `fileGlobals.has(cleanKey)`.

## [0.2.22] — 2026-08-18 — (rolled into 0.2.23)

## [0.2.21] — 2026-08-18 — lint direct calls to magic methods

Info-level squiggle on `x.__get(i)` / `x.__set(i, v)` / `x.__add(y)`
and other dunder methods called directly, with a concrete
alternative:

```
avoid calling magic method '__get' directly — use bracket syntax: `x[i]`
avoid calling magic method '__add' directly — use `+`
avoid calling magic method '__iter' directly — use `for x in …` (loops call this automatically)
```

Dunder methods are the internal protocol behind bracket syntax and
operator overloads — user code should call the sugar, not the
implementation. `x[i]` reads better than `x.__get(i)` and produces
identical IR.

Exempted:

- `self.__X(…)` — calling your own dunder from another method is the
  canonical stdlib pattern (e.g. `List.first()` calls `self.__get(0)`
  because bracket syntax on `self` isn't available inside the class).
- Method definitions (`define __get(self, i: Int) …`) — those are
  where dunders are supposed to appear.
- Docstring examples (`--- xs.__get(0) is equivalent to xs[0] ---`) —
  the fence-tracked skip keeps prose examples quiet.

## [0.2.20] — 2026-08-18 — warn when `from X use { name }` isn't exported

Previously the extension only validated the module path (`from .foo use {…}`)
and silently accepted every name in `{…}`. Typos like

```quirk
from .frontmatter use { split_frontmatter }
```

against a module that actually defines `split_formatter` compiled fine in
the editor and only surfaced at compile time with

```
[ERROR] module '.frontmatter' does not export symbol 'split_frontmatter'
```

Now: each name in the braces is validated against the target module's
real exports (top-level `define/struct/enum/type/interface`,
re-exported names, enum variants, tagged-union arms). A missing name
shows up as an inline warning in the editor:

```
'module '.frontmatter' does not export symbol 'split_frontmatter'
```

Cross-module lookups are cached per document, so a file that imports
`Int` five times from `typing` only pays the module-read cost once.

## [0.2.19] — 2026-08-17 — `=>` single-statement control-flow snippets

Companion to Quirk 5.3.0's new single-statement control-flow form.
Three new snippets:

  `if=>`     → `if ${1:condition} => $0`
  `while=>`  → `while ${1:condition} => $0`
  `for=>`    → `for ${1:item} in ${2:iterable} => $0`

The existing braced snippets (`if`, `while`, `for`) still work —
these are opt-in for the compact form.

## [0.2.18] — 2026-08-14 — track declarations in top-level control-flow blocks

`DiagnosticsProvider` was silently dropping every declaration inside
a top-level `if / for / while / match` body in script-mode files:

```quirk
if cmd == "build" {
    site := "."                    // declaration dropped
    if argv.length() >= 3 { site = argv.__get(2) }
    build(site)                     // → "'site' is not defined."
}
```

Root cause: the guard `if (isInsideFunc || isTopLevel)` was
gating declaration tracking on `braceDepth === 0 || currentFuncDepth
!= -1`. A script-mode `if` body sits at `braceDepth > 0` with no
enclosing `define`, so both were false and the whole tracking pass
was skipped. The comment above the guard even said `braceDepth > 0
outside a function means we're inside a struct body` — that
assumption breaks for script-style code.

Now the provider explicitly tracks struct/enum/interface body
regions via `structBodyDepth`, and declaration tracking is gated on
`isInsideFunc || !isInsideStructBody`. Script-mode top-level
control flow works; struct-body false positives (declarations
mis-identified from `field: Type` lines) stay suppressed.

## [0.2.17] — 2026-08-14 — 4-space indent in every snippet, not tabs

Every snippet body was inserting a literal `\t` for indentation.
In an editor configured for 4-space indent (Quirk's canonical
style), that showed up as a real tab character, mixing with the
surrounding spaces.

Fixed in two places:

- `snippets.json` — 34 `\t` occurrences → 4 spaces.
- `src/CompletionProvider.ts` — 39 `\n\t` occurrences in the
  runtime snippet strings (keyword completions like `define`,
  `struct`, `if`, `match`, and the __magic-method templates)
  → `\n    `.

The `out/` directory is rebuilt with the updated strings so the
fix ships in the packaged VSIX.

## [0.2.16] — 2026-06-20

### Stop flagging parameters after a function-call default value

`DiagnosticsProvider` split the parameter list with a single regex
whose default-value alternative `\([^)]*\)` doesn't handle nested
parens. For a signature like

```
define request(method: String, ..., params: Map = Map(),
               follow_redirects: Bool = true) -> Response
```

the matcher consumed `headers: Map = Map(`, then the fallback
alternative `[^,)]+` collapsed everything from there to the next
top-level `)`, swallowing `params` and `follow_redirects`. Both
got flagged `'params' is not defined.` and `'follow_redirects' is
not defined.` everywhere they were used inside the body, even
though the compiler accepted the code without complaint.

Replaced with a paren/bracket/brace depth-aware hand-coded
splitter that walks the parameter string and emits one segment
per top-level comma. Default values containing function calls,
nested lists, or tuples now split correctly:

  - `headers: Map = Map()`   ✓ now recognised
  - `pairs: List = [1, 2]`   ✓
  - `pos: Tuple = (1, 2)`    ✓

The regex stays for the per-segment name extraction (a single
identifier at the start), which is simple and bounded.

## [0.2.15] — 2026-06-19

### TextMate grammar: `extend`, type aliases, and relative imports

Three drift fixes against compiler v3.4.0+ syntax:

  - `extend Foo { ... }` (used by user code that bolts methods
    onto a struct from another module) is now highlighted as a
    declaration the same way `struct Foo { ... }` is.

  - `from ..element use { Element }` and similar parent-relative
    imports — the form added in compiler v3.4.0 to support
    multi-file packages like `html` — now syntax-highlight the
    dotted path correctly. Same fix applied to `from .x use`,
    `from x.y use`, and the bare `use ...` statement.

  - `data/stdlib-index.json` regenerated. The `html` package's
    488 symbols (Element, tag combinators, attribute helpers,
    escape/raw) are now indexed for completion and hover.

### LSP (quirk-lsp 0.19.0) sees `extend`, `type`, and `..` too

Mirrors the grammar changes on the LSP side so document-symbol
panels and Go-To-Definition pick up:

  - `extend Foo { ... }` blocks (DECL_PATTERNS + TOP_LEVEL_RE)
  - `type Name = T` type aliases (new `type_alias` symbol kind)
  - `from ..pkg use` / `use ..pkg` (relative-import regex)

Also adds the Option/Result combinator names (`Some`, `None`,
`Ok`, `Err`) to the builtin-identifier set so they stop being
reported as "unknown" in scope-resolution warnings.

## [0.2.14] — 2026-06-18

### Interpreter picker stops scanning /tmp and friends

"Select Quirk Interpreter" was walking up to 6 directories above
every open `.quirk` document and scanning each one for `.venv`
dirs. Files opened from `/tmp/<something>/src/file.quirk` ended
up triggering a scan of `/tmp` itself, which surfaced every
stale `.venv` left there by prior experiments — the picker grew
to dozens of entries and stalled on `stat()` calls.

Two guards:
- `SCAN_BLOCKLIST` — `scanForVenvs` refuses to descend into
  system roots (`/tmp`, `/var`, `/proc`, `/sys`, `/dev`, `/run`,
  `/snap`, `/usr`, `/opt`, and `/` itself), even when the
  upward walk lands there. Exception: if the user explicitly
  added one as a workspace folder, we honor it.
- Upward walk caps at `$HOME` — for docs inside the user's
  home, capping at home is the natural top of any project
  tree; for docs outside, the blocklist catches the system
  paths immediately.

The picker now opens in roughly the time of a single stat()
call regardless of how cluttered `/tmp` is.

## [0.2.13] — 2026-06-13

### Stdlib index now covers tagged unions and extend-block methods

The pre-built stdlib symbol index (`data/stdlib-index.json`) was
missing the canonical v2.4.4+ types — `Option[T]`, `Result[T,E]`,
their variants `Some` / `None` / `Ok` / `Err`, and every method
declared inside an `extend X { ... }` block (e.g. `Option.is_some`,
`Option.unwrap_or`, `Result.is_ok`). The generator only knew about
`struct X { ... }`-style declarations.

This release teaches `tools/gen_stdlib_docs.py` to recognize:

- `type Name[T] = Variant1(...) | Variant2(...)` — emits the
  union itself and each variant as a documented entry.
- `extend Name { ... }` — methods inside qualify as `Name.method`
  and end up in the index next to the struct they extend.
- Inline single-line docstrings `--- text ---` (in addition to
  the multi-line `--- ... ---` block form). Several stdlib files
  use the inline shape; previously they yielded zero index entries.

Index size jumped from 287 → 390 symbols, ~342 → ~467 documented
entries. Hover now resolves `Option`, `unwrap_or`, `is_ok`, and
the rest of the canonical sum-type API.

## [0.2.12] — 2026-06-12

### Hover for stdlib symbols, even when not explicitly `use`d

Previously, hovering over an stdlib name like `argv` in
`sys.argv()` produced nothing — `executeDefinitionProvider` only
resolves names reachable via an `from sys use { argv }` import.
Module-alias access dropped through to "no hover."

v0.2.12 ships a pre-built **stdlib symbol index** alongside the
extension and uses it as a hover fallback. The index is generated
by `tools/gen_stdlib_docs.py` in the compiler repo (run `make
docs` to refresh) and bundles 287 documented stdlib symbols —
signatures + docstrings extracted from in-source `---` blocks.

Resolution order in `HoverProvider`:
1. Keywords / known constants
2. Magic methods (`__init`, `__str`, …)
3. Built-in struct types (`String`, `List`, …) — live read from
   `packages/typing`
4. `executeDefinitionProvider` (existing path — works for any name
   reachable via imports in the current file)
5. **NEW: stdlib symbol index** (`data/stdlib-index.json`)

The index is loaded lazily on first hover and cached for the
session.

## [0.2.11] — 2026-06-10

### Catch up with compiler v2.4.1 — generic tagged unions

The type-alias regex now accepts an optional `[T, U]` clause between
the type name and the `=`:

```
type Option[T] = Some(value: T) | None()
```

Type params are themselves registered in `fileGlobals` so payload
annotations (`value: T`) don't false-flag, and the existing RHS
variant-walk still finds `Some` / `None`. Without this patch a
generic tagged-union file fired ~14 phantom "is not defined"
warnings (`Option`, `T`, `Some`, `None`, `E`, …).

## [0.2.10] — 2026-06-10

### Catch up with compiler v2.4.0 — tagged unions

The v2.4.0 compiler introduced tagged unions:

```quirk
type Result = Ok(value: Int) | Err(msg: String)
```

Without IDE catch-up, the extension fired 15 false-positive
"X is not defined" warnings against a basic tagged-union file
(variant decls, construction sites, `case Ok =>` arms). v0.2.10
closes those gaps.

### Diagnostics

* **Variant constructors collected.** The type-alias regex now
  walks the RHS for `Capitalized(` patterns and registers each
  variant identifier in `fileGlobals`. Covers the decl line itself
  (`Ok` / `Err`) and unblocks all downstream uses (`Ok(42)`,
  `case Err =>`, etc.).
* **`case Variant as v` registers `v` as a local.** The existing
  case-bind regexes only matched `case x` / `case (a, b)` shapes.
  Added a `case <CapitalizedType> as <bind>` regex so the body's
  `v.field` accesses don't false-flag as undefined.

### Grammar

* New `case <Variant>` rule in `keywords` — capitalized identifiers
  in case position color as `entity.name.type.variant.quirk` so the
  variant tag stands out the same way `case Int =>` does in
  primitive type-matches.

### Snippets

* `tunion` — `type Result = Ok(value: Int) | Err(msg: String)`
* `tmatch` — match block with `case Variant as v => ` narrow-bind
  shape pre-filled.

## [0.2.9] — 2026-06-08

### Fix: enum variant `Name = literal` no longer paints as keyword arg

The `keyword-arguments` rule (`ident = value` → `variable.parameter`
coloring, intended for `func(name = value)`) was unconstrained and
fired anywhere a bare identifier preceded `=`. Inside an enum body:

```quirk
enum Gender(String) {
    Male
    Female = "F"      // Female painted orange (parameter color)
    Other
}
```

`Female` got the parameter color while `Male` / `Other` (no `=`)
stayed identifier-colored. Inconsistent and visually misleading.

Tightened the lookbehind from `(?<![.\[])` to `(?<=[(,]\s*)` — the
ident must be immediately inside an argument list (after `(` or `,`,
possibly across a newline for multi-line calls). Multi-line keyword
args still work; bare top-level `Name = value` patterns no longer
mis-color.

## [0.2.8] — 2026-06-08

### Catch up with compiler v2.3.1 — enum accessors are methods now

The six enum accessors switched from property to method shape in
the compiler (matches the rest of Quirk's API: `list.length()`,
`set.size()`, etc.). Extension updates to match:

**Completions** now insert with parens, kind=Method, cursor lands
between the parens:

| Insert | Was |
|---|---|
| `values()` | `values` |
| `names()` | `names` |
| `variants()` | `variants` |
| `value()` | `value` |
| `name()` | `name` |
| `ordinal()` | `ordinal` |

**Grammar** tightened: `enum-class-properties` now uses a negative
lookahead — `.values()` (correct, with parens) falls through to
`method-calls` and gets the method color; `.values` (no parens,
which is a compile error in v2.3.1) keeps the constant-property
color so the wrong shape is visually flagged.

`enum-instance-properties` already had the no-parens lookahead from
v0.2.7, so `.value` / `.ordinal` / `.name` without parens stay
property-colored (compile error), and the `()` form falls through
to method-calls.

## [0.2.7] — 2026-06-07

### Catch-up with the compiler's v2.2.16 and v2.3.0 enum surface

Adds IDE support for the enum-magic features that landed in the
compiler between vscode 0.2.6 and now.

**New completions on enum classes (`Gender.`):**

| Item | Kind | Description |
|---|---|---|
| `values` | property | `List` of backing values (v2.2.13) |
| `names` | property | `List<String>` of variant identifiers (v2.2.16) |
| `variants` | property | `List` of variant instances (v2.2.16) |
| `parse(...)` | method | Safe lookup, returns `EnumName?` (v2.2.16 / v2.3.0) |

**New completion on enum instances (`g.`):**

| Item | Kind | Description |
|---|---|---|
| `ordinal` | property | i32 declaration-order index (v2.2.16) |

Each completion ships rich Markdown docs with usage examples in
the suggestion popup.

### Grammar

* `Gender.names` and `Gender.variants` now color as constant
  properties (same shade as the v0.2.6 `Gender.values` rule). If
  themed properly, `Gender.names()` (incorrect — `.names` doesn't
  take parens) visually flags as a property rather than a method.
* New `enum-instance-properties` rule colors `.value`, `.ordinal`,
  `.name` distinctly from `.foo()` method calls. `.str` falls
  through to `method-calls` since it's a real method (takes parens).

### Diagnostics

Verified against the new compiler features:

* `enum Prices(Double) { Pi = 3.14, Half = 0.5, Neg = -1.5 }` — the
  v0.2.5 variant regex already accepts numeric values; no change
  needed.
* `for v in EnumName` — bare enum name in iterable position. The
  enum name is already registered in `fileGlobals` at pass 1, so
  the pass-2 identifier scanner doesn't false-flag it.
* `x: Int? = null` — nullable primitive declarations. `null` is in
  the keyword set and `Int` in builtins, so neither false-flags.

## [0.2.6] — 2026-06-06

### Syntax: `Gender.values` colors as a property, not a method

The TM grammar's `method-calls` rule matches any `.foo(` pattern and colors `foo` as a method name. That fires on `Gender.values()` too — but `.values` is a class-level *property accessor* (returns a `List`), not a method, so writing it with `()` is a usage error. The old highlight made the mistake look legitimate.

New `enum-class-properties` rule (placed before `method-calls`) matches `<Capitalized>.values` regardless of trailing parens and colors it as `variable.other.property.constant.quirk`. Themes that distinguish property vs method names now visually flag `Gender.values()` as wrong.

The completion item for `values` also pins `insertText: 'values'` explicitly — no editor setting can make it auto-paren now.

## [0.2.5] — 2026-06-06

### Backed-enum diagnostics actually fire now

0.2.4 added a variant regex that handled `Male = "male"` form, but
tested it against raw source — and the diagnostics provider runs
its regexes against the *masked* line where `maskLine()` has
replaced string contents with whitespace. So `Male = "male"`
arrived as `Male =        ` and the regex (which required a real
string literal or digit after `=`) never matched. Variants stayed
unrecognised; the warnings stayed up.

Widened to accept `^\s*<ident>\s*(?:=.*)?$` — the literal-shape
constraint dropped, since the post-mask `=.*` is whatever the
parser was going to scan anyway. Catches all three variant shapes
(unbacked, String-backed, Int-backed) consistently.

## [0.2.4] — 2026-06-06

### Backed-enum support (matches compiler v2.2.4+)

The diagnostics provider used to flag variant declarations inside a backed enum as `'Male' is not defined.`:

```quirk
enum Gender(String) {
    Male = "male"       // ← warning
    Female = "female"   // ← warning
    Other = "other"     // ← warning
}
```

Two parsing gaps caused this:

1. The variant regex required the line to end after the identifier, so `Male = "male"` didn't register as a declaration.
2. The enum decl regex didn't explicitly allow the `(BackingType)` clause; new inline-variant forms with `= literal` were missed.

Both regexes updated. Variant declarations with String, Int, and Double literal values now parse cleanly; commas between inline variants (`enum Small { A, B, C }`) are also accepted.

### `.value` and `.values` discoverability

New completions for enum class and instance dot-access:

- `Gender.` → lists every variant **plus** the class-level `values` accessor (v2.2.13's `EnumName.values → List`).
- `g.` where `g: Gender` → `value` (backing value), `str()` (variant name), `name` (alias for `str()`), each with rich documentation cards and code snippets.

The enum-instance branch fires when the inferred type matches an `enum Name` declaration in the file, so structurally-typed variables get the right completions even without an explicit annotation.

## [0.2.0] — 2026-05-28

First public release. Ships as a `.vsix` attached to a GitHub Release rather than via the VSCode Marketplace — see the README for the install command. Bundles the IDE work that landed alongside the Quirk 1.0.0 compiler.

### Debugger
- Full Debug Adapter Protocol bridge to qdb — gutter breakpoints, F5 / F10 / F11 stepping, Call Stack, Variables panel, hover-evaluate for identifiers.
- Inline value decorations on paused lines (Pylance-style) — driven by a custom `InlineValuesProvider` that skips keywords, comments, string contents, and method/call chains.
- Run/Debug combo button in the editor title with grouped sections: *Run File*, *Run File in Dedicated Terminal*, *Debug File*, *Debug using launch.json*.
- `launch.json` schema with snippets and the standard `program` / `args` / `cwd` / `env` / `stopOnEntry` / `compilerPath` / `quirkHome` fields.
- `QUIRK_HOME` auto-resolution: the adapter pulls the workspace setting and propagates it to the debuggee so `runtime.so` + the stdlib resolve correctly.

### Language services
- **Hover kind prefixes** matching Pylance shape: `(function)`, `(method)`, `(struct)`, `(enum)`, `(interface)`, `(type alias)`, `(parameter)`, `(constant)`, `(variable)`. Lambda-bound names (`c := fn(...)`) promote to `(function)`.
- **Ctrl+click navigation** now jumps to lambda parameters and variadic `...args` parameters (previously only `define foo(...)` params worked).
- **Variadic-param diagnostics fix** — `...args` no longer trips a phantom "args is not defined" warning inside the lambda body.

### Syntax
- Tokenization fix: the spread operator (`...`) is matched before the range operator (`..`), so `...args` no longer renders as `..` + `.args` in error-colored garbage.

## [0.1.3] and earlier

Initial preview releases — syntax highlighting, completions, diagnostics, hover, outline, rename, references, formatting.
