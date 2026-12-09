#!/usr/bin/env bash
# Two files of one project (a quirk.toml above them) each defining the same
# top-level names — a private `_name()`, a struct `Item` — each file reaching
# its own, called directly and from a closure. (Every file of a project was
# the module `<project>` and its functions `<Project>$<name>`: src/a.qk's
# `_name` and src/b.qk's were one function, whichever came last.) Again with
# the project in a folder whose name ends in `libs` / `packages`
# (~/quirk-libs/ui, site-packages/ui): taken for a stdlib folder, its files
# had one prefix again (`Ui$_pick` for two files' `_pick`).
set -uo pipefail
cd "$(dirname "$0")/.."
QUIRK="${QUIRK:-$PWD/bin/quirk}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
status=0
for at in . my-libs site-packages; do
    app="$work/$at/app"
    mkdir -p "$app/src"
    printf 'name = "app"\nversion = "0.1.0"\n' > "$app/quirk.toml"
    for m in a b; do
        cat > "$app/src/$m.qk" <<Q
struct Item {
    label: String
    define __init(self) -> void { self.label = "$m item" }
}

define _name() -> String {
    return "$m"
}

define from_$m() -> String {
    f := fn() { return _name() }
    return String(f()) + _name() + " " + Item().label
}
Q
    done
    cat > "$app/main.qk" <<'Q'
from src.a use { from_a }
from src.b use { from_b }

define main() -> void {
    print(from_a() + " / " + from_b())
}
Q
    out=$(cd "$app" && "$QUIRK" run --no-cache main.qk 2>&1)
    if [ "$out" = "aa a item / bb b item" ]; then
        echo "  ok two files of a project with the same names (in $at/): each its own (direct, in a closure, a struct)"
    else
        echo "FAIL ($at/): $out (expected: aa a item / bb b item)"
        status=1
    fi
    # The package used by name (`use app` from its tests/, through
    # src/index): each file's private `_pick` its own, of its own signature.
    mkdir -p "$app/tests"
    cat > "$app/src/c.qk" <<'Q'
define _pick(entry: Any) -> List {
    e: List = entry
    return [String(e[0]), String(e[1])]
}
define from_c() -> List { return _pick(["x", "y"]) }
Q
    cat > "$app/src/d.qk" <<'Q'
define _pick(v: Int, fallback: Int) -> Int { return v != -1 ? v : fallback }
define from_d() -> Int { return _pick(-1, 5) }
Q
    printf 'from .c use { from_c }\nfrom .d use { from_d }\n' > "$app/src/index.qk"
    printf 'use app\ndefine main() -> void {\n    print(String(app.from_c()) + " " + String(app.from_d()))\n}\n' > "$app/tests/t.qk"
    out=$(cd "$app" && "$QUIRK" run --no-cache tests/t.qk 2>&1)
    if [ "$out" = "[x, y] 5" ]; then
        echo "  ok a package's files' private functions of one name (in $at/, used by name): each its own"
    else
        echo "FAIL ($at/, used by name): $out (expected: [x, y] 5)"
        status=1
    fi
done
exit $status
