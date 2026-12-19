#!/bin/bash
# Each stdlib package's pin (Makefile STDLIB_TAG_<name>) against the newest
# vX.Y.Z tag of its repo, github.com/<owner>/quirk-<name>. Exits 1 when one
# is behind: `make check-stdlib-pins`.
#
#   tools/check_stdlib_pins.sh <owner> "<held packages>" name=vX.Y.Z ...
set -uo pipefail
owner=$1; hold=" $2 "; shift 2
behind=0
for pin in "$@"; do
    name=${pin%%=*}; tag=${pin#*=}
    # "<sha> <tag>", oldest first; a tag on the same commit as an older one
    # is a second name for that release, not a newer one (sqlite's v2.8.1
    # is v1.0.0's commit).
    newest=$(git ls-remote --tags --refs "https://github.com/$owner/quirk-$name.git" 2>/dev/null \
        | sed -n 's#^\([0-9a-f]*\).*refs/tags/\(v[0-9]*\.[0-9]*\.[0-9]*\)$#\2 \1#p' | sort -V \
        | awk '!seen[$2]++ { print $1 }' | tail -1)
    if [ -z "$newest" ]; then
        echo "  ? $name: no tags found (pinned $tag)"; behind=1
    elif [ "$newest" = "$tag" ]; then
        echo "  ✓ $name $tag"
    elif [ "$(printf '%s\n%s\n' "$tag" "$newest" | sort -V | tail -1)" = "$tag" ]; then
        echo "  ✓ $name $tag (newer than its newest tag $newest?)"
    elif [[ "$hold" == *" $name "* ]]; then
        echo "  - $name $tag (held; $newest is out)"
    else
        echo "  ✗ $name pinned $tag, $newest is out: STDLIB_TAG_$name ?= $newest"; behind=1
    fi
done
if [ $behind -ne 0 ]; then
    echo "Stdlib pins behind their releases (or STDLIB_PIN_HOLD=\"<names>\" to keep them)."
    exit 1
fi
echo "Stdlib pins: none behind its newest release."
