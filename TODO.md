# Quirk TODO

Bigger pieces of work, roughly in priority order. Small fixes go straight
into a release; this list is for things that need a plan.

## 1. Native Windows port — release (Stage 5)

First Windows release in 7.25.0 (experimental): `install.ps1`, package
manager, AOT, venvs, REPL; a failing Windows job in `test.yml` since
7.28.0; the release job fails on a broken Windows build since 7.29.0. See
[quirk-compiler/docs/WINDOWS-PORT.md](quirk-compiler/docs/WINDOWS-PORT.md).

## 2. `ui` follow-ups

Done in ui 1.1 (compiler 7.26.0): selection + clipboard, TextArea,
ScrollView, Dropdown, tooltips; ui 1.2 (7.29.0): undo / redo,
RadioGroup, ProgressBar, Tabs; ui 1.3 (7.30.0): menus, context menus,
TreeView, Table; ui 1.4 (7.31.0): word wrap, editable cells,
ColorPicker, FileDialog, drag and drop; ui 1.5 (7.32.0): working menu
shortcuts, SplitView, Toolbar, StatusBar, DatePicker; ui 1.6 (7.33.0):
TrueType fonts, ListItem icons, Canvas, animations; window 1.4
(7.36.0): high DPI; ui 1.7 (7.37.0): IME / composed text input; window
1.6 (7.38.0): font fallback; window 1.7 / ui 1.8 (7.39.0): right-to-left
text; ui 1.9 (7.40.0): accessibility tree (app.accessibility(), on_access).
window 1.8 / ui 1.10 (7.41.0): Windows UI Automation bridge, experimental
(QUIRK_ACCESSIBILITY=1) — turn it on by default once tried with NVDA /
Narrator. Next: macOS NSAccessibility, Linux AT-SPI. For RTL, explicit
direction marks (embeddings / isolates) and per-paragraph direction in
word-wrapped areas; complex scripts beyond joining forms (Indic) would
need a shaping engine.

## 3. `web` follow-ups

web 1.0 (7.42.0): routes, middleware, Router, Request / Response helpers,
static files, templates, errors, keep-alive server, TestClient, `quirk new
--web`. Next ideas: WebSockets (`app.ws`), multipart uploads, sessions
(signed cookies), gzip, HTTPS in the server (TLS through the runtime's
OpenSSL), a dev mode that restarts on file changes.

## 4. `live` follow-ups

live 1.0 (7.43.0): server components, events, patching, live pages with
q-link navigation, TestSession. live 2.0 (7.44.0): Vue-style components
(struct + .html template: `{{ }}`, `@click`, `model=`, `<Component />`,
props, emit, slots), `index.html` base page, widgets as an alternative,
`live.Router` taking page structs, `quirk new --live`, run-time reflection
in the compiler. Next ideas: scoped component CSS (`<style>` in a
template), `v-show`-like `:show`, computed values cached per render, more
widgets, `on_leave`, `web.static` relative to the app, server
push (a component updating itself from a timer or another visitor:
needs streaming responses — SSE — in web), loading states, file uploads,
and moving components to the browser later if a JS / WebAssembly backend
is ever added.

## 5. Bug: an `extend` method doesn't see its own file's imports

Found in Quirk IDE (7.137.0): in `src/extensions/ext_view_keys.qk`, an
`extend ViewInput` method calling `base64.encode(png)` (the file has `use
encoding.base64`; the struct's own file, ext_view.qk, imports no
`encoding`) compiled, but called `encoding.hex`'s `encode` — some other
module of the program uses `encoding.hex`. With `from encoding.base64 use
{ encode as b64_encode }` the method fails with "Unknown function
'b64_encode'". Top-level functions of the same file work (the IDE now
calls one). A small program with an `extend` in another file, a circular
`use` and `encoding.hex` elsewhere didn't reproduce it: something more
of the IDE's shape (many extend files of one struct?) is needed. Wanted:
the method's body resolved in its own file's scope, and an unknown
module never falling back to another module's function of that name.

## 6. Bug: a `?:` of two Int fields crashes the code generator

Found in Quirk IDE (7.139.0): in `ExtView.draw` (src/extensions/ext_view.qk,
`struct ExtView : ui.Column`), `win.rect(self.x, self.y, self.width,
self.height, self.background != -1 ? self.background : t.background)` —
`background: Int` its own field, `t: ui.Theme` — passed `quirk --check`
but `quirk test` aborted in LLVM: "PHINode::setIncomingValue: All
operands to PHI node must be the same type as the PHI node!". The same
with an `if` into a local compiles. Probably one arm's value is loaded as
another LLVM type (the field shadowing ui's `background`, or a boxed
Theme field). Wanted: both arms brought to one type, or a type error
from --check.

## Housekeeping

- Optional: Open VSX ownership claim for `Quirk` (Option 4) to get the
  "verified" badge.
