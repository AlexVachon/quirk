#!/usr/bin/env bash
# Two files of one project (a quirk.toml above them) each defining the same
# top-level names — a private `_name()`, a struct `Item` — each file reaching
# its own, called directly and from a closure. (Every file of a project was
# the module `<project>` and its functions `<Project>$<name>`: src/a.qk's
# `_name` and src/b.qk's were one function, whichever came last.)
set -uo pipefail
cd "$(dirname "$0")/.."
QUIRK="${QUIRK:-$PWD/bin/quirk}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/app/src"
printf 'name = "app"\nversion = "0.1.0"\n' > "$work/app/quirk.toml"
for m in a b; do
    cat > "$work/app/src/$m.qk" <<Q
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
cat > "$work/app/main.qk" <<'Q'
from src.a use { from_a }
from src.b use { from_b }

define main() -> void {
    print(from_a() + " / " + from_b())
}
Q
out=$(cd "$work/app" && "$QUIRK" run --no-cache main.qk 2>&1)
if [ "$out" = "aa a item / bb b item" ]; then
    echo "  ok two files of a project with the same names: each its own (direct, in a closure, a struct)"
else
    echo "FAIL: $out (expected: aa a item / bb b item)"
    exit 1
fi
