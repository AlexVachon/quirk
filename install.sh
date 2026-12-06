#!/usr/bin/env sh
# Quirk installer — fetches the latest GitHub Release and unpacks it.
#
# One-liner:
#     curl -fsSL https://raw.githubusercontent.com/AlexVachon/quirk/main/install.sh | sh
#
# Environment knobs (rarely needed):
#     QUIRK_REPO     — owner/repo  (default: AlexVachon/quirk)
#     QUIRK_VERSION  — tag to install, e.g. v1.0.0  (default: latest release)
#     INSTALL_DIR    — install root  (default: ~/.quirk)
#
# Layout after install:
#     $INSTALL_DIR/bin/quirk
#     $INSTALL_DIR/bin/runtime.so
#     $INSTALL_DIR/packages/...    (stdlib — pre-1.0.8 used `libs/` here)
#
# The script does NOT touch your shell rc files — it prints the two lines
# to add so you can put them wherever you keep your env.

set -e

QUIRK_REPO="${QUIRK_REPO:-AlexVachon/quirk}"
INSTALL_DIR="${INSTALL_DIR:-$HOME/.quirk}"

# --- Argument parsing -------------------------------------------------------
# Accept a real flag in addition to the env var. Lets users write
#     curl … | sh -s -- --with-extension
# instead of the easy-to-mess-up
#     curl … | INSTALL_EXTENSION=1 sh
# (the latter still works, but the env var has to land on `sh`, not on
# `curl` — common foot-gun for first-time users).
while [ $# -gt 0 ]; do
    case "$1" in
        --with-extension|--install-extension) INSTALL_EXTENSION=1 ;;  # --install-extension is the legacy spelling
        --no-extension) INSTALL_EXTENSION=0 ;;
        --code-cmd=*)  CODE_CMD="${1#*=}" ;;
        --version=*)   QUIRK_VERSION="${1#*=}" ;;
        --dir=*)       INSTALL_DIR="${1#*=}" ;;
        -h|--help)
            cat <<'EOF'
Usage: install.sh [flags]
  --with-extension        Also install the Quirk VSCode extension
  --no-extension          Don't install the extension (default)
  --code-cmd=<cmd>        Editor CLI to install into (default: code)
  --version=vX.Y.Z        Pin to a specific release (default: latest)
  --dir=<path>            Install root (default: ~/.quirk)
Env var equivalents: INSTALL_EXTENSION, CODE_CMD, QUIRK_VERSION, INSTALL_DIR
EOF
            exit 0
            ;;
        *)
            echo "install.sh: unknown flag '$1' — see --help" >&2
            exit 2
            ;;
    esac
    shift
done

# --- Platform detection -----------------------------------------------------
os=$(uname -s | tr '[:upper:]' '[:lower:]')
arch=$(uname -m)
case "$os" in
    linux)
        case "$arch" in
            x86_64|amd64) arch=x86_64 ;;
            *)
                echo "Unsupported Linux architecture: $arch"
                echo "Quirk ships Linux x86_64 and macOS arm64; see source-build instructions."
                exit 1
                ;;
        esac
        ;;
    darwin)
        # First macOS-shipping release was 1.3.0. Tarballs are produced by
        # the macos-arm64 release job; older tags won't have them, so a
        # download miss falls through to source-build instructions rather
        # than crashing the script.
        case "$arch" in
            arm64|aarch64) arch=arm64 ;;
            *)
                echo "Unsupported macOS architecture: $arch (only arm64 is built)"
                echo "Build from source: https://github.com/${QUIRK_REPO}#macos"
                exit 1
                ;;
        esac
        ;;
    *)
        echo "Unsupported OS: $os"
        echo "Build from source: https://github.com/${QUIRK_REPO}#building"
        exit 1
        ;;
esac

# --- Resolve version --------------------------------------------------------
# The compiler ships under tags like `vX.Y.Z`; the VSCode extension ships
# under `vscode-vX.Y.Z`. GitHub's /releases/latest returns whichever was
# published most recently — so once an extension release lands, blindly
# trusting /latest sends us off looking for a compiler tarball at
# `vscode-v0.2.1`. List releases instead and pick the first whose tag
# matches `v<digit>...` — that's a compiler release. Pre-releases
# (`v7.4.0-rc.1`, any `-`) are skipped; pin one with --version.
if [ -z "${QUIRK_VERSION:-}" ]; then
    api="https://api.github.com/repos/${QUIRK_REPO}/releases?per_page=30"
    tag=$(curl -fsSL "$api" \
        | grep -E '"tag_name"\s*:\s*"v[0-9][^"-]*"' \
        | head -1 \
        | sed -E 's/.*"tag_name"\s*:\s*"([^"]+)".*/\1/')
    if [ -z "$tag" ]; then
        echo "Failed to resolve a compiler release from $api" >&2
        echo "(maybe no v<digit>... tags yet, or the network is unreachable)" >&2
        exit 1
    fi
else
    tag="$QUIRK_VERSION"
fi
version="${tag#v}"
pkg="quirk-${version}-${os}-${arch}"
url="https://github.com/${QUIRK_REPO}/releases/download/${tag}/${pkg}.tar.gz"

echo "Installing Quirk ${version} → ${INSTALL_DIR}"

# --- Download + verify ------------------------------------------------------
tmpdir=$(mktemp -d)
trap 'rm -rf "$tmpdir"' EXIT
# A 404 on macOS happens when the requested tag was cut before v1.3 (the
# first release with darwin tarballs). Print the source-build escape
# hatch instead of dying with a cryptic curl error.
if ! curl -fSL --progress-bar "$url" -o "$tmpdir/quirk.tar.gz"; then
    if [ "$os" = "darwin" ]; then
        echo ""
        echo "No prebuilt macOS tarball for ${tag} — first macOS tarballs ship in v1.3."
        echo "Either pin --version=v1.3.0 (or later) or build from source:"
        echo "  brew install llvm@14 bdw-gc openssl@3"
        echo "  git clone https://github.com/${QUIRK_REPO}.git"
        echo "  cd quirk/quirk-compiler"
        echo "  LLVM_CONFIG=\$(brew --prefix llvm@14)/bin/llvm-config make"
        echo "  export QUIRK_HOME=\$(pwd) PATH=\$QUIRK_HOME/bin:\$PATH"
    else
        echo "Download failed: $url" >&2
    fi
    exit 1
fi

# Best-effort SHA256 check — the release also publishes a .sha256 sidecar
# so a tampered tarball without a matching sidecar gets caught here. macOS
# ships `shasum` not `sha256sum`, so dispatch by availability.
if command -v sha256sum >/dev/null 2>&1; then
    sha_cmd="sha256sum"
elif command -v shasum >/dev/null 2>&1; then
    sha_cmd="shasum -a 256"
else
    sha_cmd=""
fi
if [ -n "$sha_cmd" ] && curl -fsSL "$url.sha256" -o "$tmpdir/quirk.tar.gz.sha256" 2>/dev/null; then
    expected=$(awk '{print $1}' "$tmpdir/quirk.tar.gz.sha256")
    actual=$($sha_cmd "$tmpdir/quirk.tar.gz" | awk '{print $1}')
    if [ "$expected" != "$actual" ]; then
        echo "Checksum mismatch! expected $expected got $actual" >&2
        exit 1
    fi
fi

# --- Extract ----------------------------------------------------------------
tar xzf "$tmpdir/quirk.tar.gz" -C "$tmpdir"
mkdir -p "$INSTALL_DIR"
# Use cp -R + delete-overwrite to handle reinstalls cleanly.
# `$INSTALL_DIR/libs` is removed for users migrating from pre-1.0.8 — the
# tarball now ships `packages/` and a leftover `libs/` would shadow it via
# the legacy-fallback lookup in the resolver.
rm -rf "$INSTALL_DIR/bin" "$INSTALL_DIR/lib" "$INSTALL_DIR/libs" "$INSTALL_DIR/packages"
cp -R "$tmpdir/$pkg/." "$INSTALL_DIR/"
chmod +x "$INSTALL_DIR/bin/quirk"

echo
echo "Installed Quirk ${version}."
echo

# --- Run-time libraries -----------------------------------------------------
# The binaries are linked against the system's LLVM 14, Boehm GC and OpenSSL
# (not bundled). A missing one only shows up as a loader error on the first
# run, so check now and say what to install. `-o` / the build cache also need
# llc-14 + gcc + the GC's link library: a warning, not a failure.
if [ "$os" = "linux" ] && command -v ldd >/dev/null 2>&1; then
    missing=$(ldd "$INSTALL_DIR/bin/quirk" "$INSTALL_DIR/bin/runtime.so" 2>/dev/null \
              | awk '/not found/{print $1}' | sort -u)
    if [ -n "$missing" ]; then
        echo "Missing system libraries — quirk won't start until they're installed:"
        for lib in $missing; do
            case "$lib" in
                libLLVM-14*) hint="LLVM 14 (Debian / Ubuntu: libllvm14, on 24.04 libllvm14t64 — on 20.04 from apt.llvm.org)" ;;
                libgc.so*)   hint="Boehm GC (Debian / Ubuntu: libgc1, on 20.04 libgc1c2; Fedora: gc)" ;;
                libssl*|libcrypto*) hint="OpenSSL ${lib##*.so.} (Debian / Ubuntu: libssl${lib##*.so.})" ;;
                *)           hint="" ;;
            esac
            echo "    $lib  ${hint}"
        done
        echo "  See https://github.com/${QUIRK_REPO}/blob/main/INSTALL.md#requirements"
        echo
    fi
    # OpenSSL is loaded when first used (7.99.0+), so ldd doesn't list it.
    if command -v ldconfig >/dev/null 2>&1 \
       && ! ldconfig -p 2>/dev/null | grep -qE 'libssl\.so\.(3|1\.1) '; then
        echo "OpenSSL not found — needed for hashes, secure random and https:"
        echo "    Debian / Ubuntu: sudo apt install libssl3   (24.04: libssl3t64; 20.04: libssl1.1)"
        echo
    fi
    tools=""
    command -v llc-14 >/dev/null 2>&1 || command -v llc >/dev/null 2>&1 || tools="$tools llc-14"
    command -v gcc >/dev/null 2>&1 || tools="$tools gcc"
    if [ -n "$tools" ]; then
        echo "Optional, to build executables (quirk -o) and cache builds — not found:$tools"
        echo "    Debian / Ubuntu: sudo apt install llvm-14 gcc libgc-dev"
        echo
    fi
fi
echo "To use it, add these to your shell profile (~/.bashrc, ~/.zshrc, …):"
echo
echo "    export QUIRK_HOME=\"$INSTALL_DIR\""
echo "    export PATH=\"\$QUIRK_HOME/bin:\$PATH\""
echo

# --- VSCode extension (opt-in) ----------------------------------------------
# Off by default — a `curl | sh` installer that silently mutates the user's
# IDE would be a surprise. Opt-in by running with INSTALL_EXTENSION=1:
#
#     INSTALL_EXTENSION=1 curl -fsSL .../install.sh | sh
#
# Only fires when the `code` CLI is on PATH. To install into a non-default
# editor (VSCodium, Cursor, etc.), set CODE_CMD accordingly:
#
#     INSTALL_EXTENSION=1 CODE_CMD=codium curl -fsSL .../install.sh | sh
CODE_CMD="${CODE_CMD:-code}"

install_quirk_extension() {
    if ! command -v "$CODE_CMD" >/dev/null 2>&1; then
        echo "INSTALL_EXTENSION=1 was set, but '$CODE_CMD' is not on PATH — skipping."
        echo "  (Set CODE_CMD=codium / CODE_CMD=cursor / etc. to target another editor.)"
        return 0
    fi
    # The releases endpoint lists newest-first; only `vscode-v*` releases
    # carry .vsix assets, so the first .vsix we find IS the latest extension.
    vsix_url=$(curl -fsSL "https://api.github.com/repos/${QUIRK_REPO}/releases" 2>/dev/null \
               | grep -oE 'https://[^"]+\.vsix' | head -n 1)
    if [ -z "$vsix_url" ]; then
        echo "Couldn't locate a published Quirk VSCode extension. Skipping."
        return 0
    fi
    echo
    echo "Installing Quirk VSCode extension into '$CODE_CMD'..."
    vsix_path="$tmpdir/quirk.vsix"
    if ! curl -fsSL "$vsix_url" -o "$vsix_path"; then
        echo "Extension download failed; skipping."
        return 0
    fi
    "$CODE_CMD" --install-extension "$vsix_path" || {
        echo "Extension install failed. You can install it manually later:"
        echo "    $CODE_CMD --install-extension $vsix_url"
    }
}

if [ "${INSTALL_EXTENSION:-0}" = "1" ]; then
    install_quirk_extension
else
    echo "VSCode extension (optional):"
    echo "    curl -fsSL https://raw.githubusercontent.com/${QUIRK_REPO}/main/install.sh | sh -s -- --with-extension"
    echo "  or download the .vsix manually:"
    echo "    https://github.com/${QUIRK_REPO}/releases"
    echo
fi
echo "Then reopen your shell and run:  quirk --version"
