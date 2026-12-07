#!/bin/bash
# Build QuirkSetup-<version>.exe (tools/windows_setup.iss, Inno Setup 6)
# from the Windows release tarball, plus its .sha256 sidecar. Windows only
# (Git Bash / the CI's bash): installs Inno Setup with Chocolatey if ISCC
# isn't there.
#
# Usage:  tools/package_windows_setup.sh <quirk-X.Y.Z-windows-x86_64.tar.gz> <outdir>
# Prints the .exe's path.
set -euo pipefail

tarball=${1:?usage: package_windows_setup.sh <tarball> <outdir>}
outdir=${2:?usage: package_windows_setup.sh <tarball> <outdir>}
compiler=$(cd "$(dirname "$0")/.." && pwd)

name=$(basename "$tarball" .tar.gz)            # quirk-7.102.0-windows-x86_64
version=${name#quirk-}
version=${version%-windows-x86_64}
[ "$version" != "$name" ] || { echo "package_windows_setup: not a windows-x86_64 tarball: $tarball" >&2; exit 1; }

iscc=""
for c in "$(command -v iscc 2>/dev/null || true)" \
         "/c/Program Files (x86)/Inno Setup 6/ISCC.exe" "/c/Program Files/Inno Setup 6/ISCC.exe"; do
    if [ -n "$c" ] && [ -f "$c" ]; then iscc=$c; break; fi
done
if [ -z "$iscc" ]; then
    echo "package_windows_setup: installing Inno Setup (choco)" >&2
    choco install innosetup -y --no-progress >&2
    iscc="/c/Program Files (x86)/Inno Setup 6/ISCC.exe"
fi

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
tar xzf "$tarball" -C "$stage"
mkdir -p "$outdir"
win() { cygpath -w "$1"; }
# (MSYS2_ARG_CONV_EXCL: Git Bash would turn the /D… switches into paths)
MSYS2_ARG_CONV_EXCL='*' "$iscc" /Q "/DAppVersion=$version" "/DSourceDir=$(win "$stage/$name")" \
    "/DOutputDir=$(win "$outdir")" "/DLicenseFile=$(win "$compiler/../LICENSE")" \
    "$(win "$compiler/tools/windows_setup.iss")" >&2
exe="$outdir/QuirkSetup-$version.exe"
[ -f "$exe" ] || { echo "package_windows_setup: ISCC made no $exe" >&2; exit 1; }
(cd "$outdir" && sha256sum "QuirkSetup-$version.exe" > "QuirkSetup-$version.exe.sha256")
echo "$exe"
