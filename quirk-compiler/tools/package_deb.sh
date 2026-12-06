#!/bin/bash
# Build quirk_<version>_amd64.deb from the Linux release tarball, for
# `sudo apt install ./quirk_<version>_amd64.deb`: apt installs the system
# libraries the binaries load (LLVM 14, the Boehm GC; OpenSSL and the -o
# tools recommended) instead of the user finding them one error at a time.
#
# Usage:  tools/package_deb.sh <quirk-X.Y.Z-linux-x86_64.tar.gz> <outdir>
# Prints the .deb's path. Needs dpkg-deb (Debian / Ubuntu).
#
# Layout: the tarball as it is, in /usr/lib/quirk (quirk finds its runtime.so
# and packages/ from its own path, so no QUIRK_HOME), /usr/bin/quirk a link
# to it, and /usr/lib/quirk/.installed-by = "apt": `quirk compiler update`
# then says how to update with apt instead of installing a second copy in
# ~/.quirk.
set -euo pipefail

tarball=${1:?usage: package_deb.sh <tarball> <outdir>}
outdir=${2:?usage: package_deb.sh <tarball> <outdir>}
compiler=$(cd "$(dirname "$0")/.." && pwd)

name=$(basename "$tarball" .tar.gz)            # quirk-7.100.0-linux-x86_64
version=${name#quirk-}
version=${version%-linux-x86_64}
[ "$version" != "$name" ] || { echo "package_deb: not a linux-x86_64 tarball: $tarball" >&2; exit 1; }

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
root="$stage/quirk_${version}_amd64"
mkdir -p "$root/DEBIAN" "$root/usr/lib/quirk" "$root/usr/bin" "$root/usr/share/doc/quirk"
tar xzf "$tarball" -C "$root/usr/lib/quirk" --strip-components=1
echo apt > "$root/usr/lib/quirk/.installed-by"
ln -s ../lib/quirk/bin/quirk "$root/usr/bin/quirk"
cp "$compiler/../LICENSE" "$root/usr/share/doc/quirk/copyright"

# Files 644, directories and the two binaries 755, whatever the umask.
find "$root/usr" -type d -exec chmod 755 {} +
find "$root/usr" -type f -exec chmod 644 {} +
chmod 755 "$root/usr/lib/quirk/bin/quirk" "$root/usr/lib/quirk/bin/runtime.so"

size=$(du -sk "$root/usr" | cut -f1)
# Alternatives: Ubuntu 24.04 renamed the libraries for 64-bit time_t
# (libllvm14t64, libssl3t64); Ubuntu 20.04's GC is libgc1c2, its OpenSSL 1.1
# (runtime.so loads 3 or 1.1, when first used: so only recommended).
cat > "$root/DEBIAN/control" <<EOF
Package: quirk
Version: ${version}
Architecture: amd64
Maintainer: AlexVachon <AlexVachon@users.noreply.github.com>
Installed-Size: ${size}
Depends: libc6 (>= 2.31), libstdc++6, libgcc-s1 | libgcc1, libllvm14 | libllvm14t64, libgc1 | libgc1c2
Recommends: libssl3 | libssl3t64 | libssl1.1, ca-certificates, llvm-14, gcc, libgc-dev
Suggests: libsdl2-2.0-0, git
Section: devel
Priority: optional
Homepage: https://github.com/AlexVachon/quirk
Description: Quirk programming language: compiler, runtime and standard library
 Quirk is a compiled, statically-typed language with Python-like syntax,
 structs, first-class functions, sum types and generics. It runs programs
 through LLVM's JIT or builds native executables (quirk -o).
 .
 This package installs the quirk command (compiler, package manager, test
 runner, language server) with its runtime and standard library in
 /usr/lib/quirk. llvm-14, gcc and libgc-dev are needed to build executables;
 libsdl2-2.0-0 for the window and ui libraries.
EOF

mkdir -p "$outdir"
deb="$outdir/quirk_${version}_amd64.deb"
dpkg-deb --root-owner-group -Zxz --build "$root" "$deb" >/dev/null
echo "$deb"
