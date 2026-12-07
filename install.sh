#!/usr/bin/env sh
# Quirk installer: everything a first install needs, in one command.
#
#     curl -fsSL https://raw.githubusercontent.com/AlexVachon/quirk/main/install.sh | sh
#
# 1. The system libraries the compiler loads (LLVM 14, the Boehm GC, OpenSSL)
#    and the tools for `quirk -o` (llc-14, gcc, the GC's link library), plus
#    SDL2 (windows) and git (packages from git): whatever is missing, with
#    apt (Debian / Ubuntu; asks for your sudo password) or Homebrew (macOS).
#    On Ubuntu 20.04 the LLVM apt repository is added (it has no LLVM 14).
# 2. The latest release (compiler + runtime + stdlib) into ~/.quirk.
# 3. QUIRK_HOME and PATH in your shell profile (~/.bashrc, ~/.zshrc, …).
# 4. A check that it runs.
#
# Flags (after `sh -s --`): see --help. Environment knobs:
#     QUIRK_REPO     — owner/repo  (default: AlexVachon/quirk)
#     QUIRK_VERSION  — tag to install, e.g. v7.101.0  (default: latest release)
#     INSTALL_DIR    — install root  (default: ~/.quirk)
#     QUIRK_INSTALL_TARBALL — a local quirk-<ver>-<platform>.tar.gz to install
#                      instead of downloading one (CI tests the installer so)
#
# Layout after install:
#     $INSTALL_DIR/bin/quirk
#     $INSTALL_DIR/bin/runtime.so
#     $INSTALL_DIR/packages/...    (stdlib — pre-1.0.8 used `libs/` here)

set -e

QUIRK_REPO="${QUIRK_REPO:-AlexVachon/quirk}"
INSTALL_DIR="${INSTALL_DIR:-$HOME/.quirk}"
INSTALL_DEPS="${INSTALL_DEPS:-1}"
MODIFY_PATH="${MODIFY_PATH:-1}"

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
        --no-deps)     INSTALL_DEPS=0 ;;
        --no-modify-path) MODIFY_PATH=0 ;;
        -h|--help)
            cat <<'EOF'
Usage: install.sh [flags]
  --version=vX.Y.Z        Pin to a specific release (default: latest)
  --dir=<path>            Install root (default: ~/.quirk)
  --no-deps               Don't install system libraries (only say what's missing)
  --no-modify-path        Don't add QUIRK_HOME / PATH to your shell profile
  --with-extension        Also install the Quirk VSCode extension
  --no-extension          Don't install the extension (default)
  --code-cmd=<cmd>        Editor CLI to install into (default: code)
Env var equivalents: QUIRK_VERSION, INSTALL_DIR, INSTALL_DEPS=0, MODIFY_PATH=0,
INSTALL_EXTENSION, CODE_CMD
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

say()  { printf '%s\n' "$*"; }
step() { printf '\n==> %s\n' "$*"; }
warn() { printf '  ! %s\n' "$*" >&2; }

# --- Platform detection -----------------------------------------------------
os=$(uname -s | tr '[:upper:]' '[:lower:]')
arch=$(uname -m)
case "$os" in
    linux)
        case "$arch" in
            x86_64|amd64) arch=x86_64 ;;
            *)
                say "Unsupported Linux architecture: $arch"
                say "Quirk ships Linux x86_64 and macOS arm64; see source-build instructions."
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
                say "Unsupported macOS architecture: $arch (only arm64 is built)"
                say "Build from source: https://github.com/${QUIRK_REPO}#macos"
                exit 1
                ;;
        esac
        ;;
    *)
        say "Unsupported OS: $os"
        say "Build from source: https://github.com/${QUIRK_REPO}#building"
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
if [ -n "${QUIRK_INSTALL_TARBALL:-}" ]; then
    local_name=$(basename "$QUIRK_INSTALL_TARBALL" .tar.gz)
    version=${local_name#quirk-}
    version=${version%-"${os}-${arch}"}
    [ "$version" != "$local_name" ] || { say "QUIRK_INSTALL_TARBALL must be a quirk-<version>-${os}-${arch}.tar.gz" >&2; exit 1; }
    tag="v$version"
elif [ -z "${QUIRK_VERSION:-}" ]; then
    api="https://api.github.com/repos/${QUIRK_REPO}/releases?per_page=30"
    tag=$(curl -fsSL "$api" \
        | grep -E '"tag_name"\s*:\s*"v[0-9][^"-]*"' \
        | head -1 \
        | sed -E 's/.*"tag_name"\s*:\s*"([^"]+)".*/\1/')
    if [ -z "$tag" ]; then
        say "Failed to resolve a compiler release from $api" >&2
        say "(maybe no v<digit>... tags yet, or the network is unreachable)" >&2
        exit 1
    fi
else
    tag="$QUIRK_VERSION"
fi
version="${tag#v}"
pkg="quirk-${version}-${os}-${arch}"
url="https://github.com/${QUIRK_REPO}/releases/download/${tag}/${pkg}.tar.gz"

say "Installing Quirk ${version} → ${INSTALL_DIR}"

tmpdir=$(mktemp -d)
trap 'rm -rf "$tmpdir"' EXIT

# --- 1. System libraries ----------------------------------------------------
# Not bundled: the binaries load the system's LLVM 14, Boehm GC and OpenSSL.
# Only what's missing is installed; nothing is upgraded or removed.
deps_note=""        # set when something couldn't be installed: shown at the end

if [ "$(id -u)" = "0" ]; then SUDO=""; else SUDO="sudo"; fi
as_root() {
    if [ -z "$SUDO" ]; then "$@"
    elif command -v sudo >/dev/null 2>&1; then sudo "$@"
    else warn "not root and no sudo: can't run: $*"; return 1
    fi
}

# The first of the names apt can install (Ubuntu 24.04 renamed libraries
# for 64-bit time_t: libllvm14t64, libssl3t64; 20.04's GC is libgc1c2).
# A candidate version, not just a record: Ubuntu 20.04 knows libgc1 (other
# packages name it) with "Candidate: (none)".
apt_pick() {
    for p in "$@"; do
        if apt-cache policy "$p" 2>/dev/null | grep -qE 'Candidate: [^(]'; then echo "$p"; return 0; fi
    done
    return 1
}
apt_installed() { dpkg-query -W -f='${Status}' "$1" 2>/dev/null | grep -q "ok installed"; }

APT_WANTS="libllvm14,libllvm14t64 libgc1,libgc1c2 libssl3,libssl3t64,libssl1.1 ca-certificates llvm-14 gcc libgc-dev libsdl2-2.0-0 git"

# The packages to install: for each wanted one, the name apt knows, if none
# of its names is installed already. Sets $want and $unknown.
apt_missing() {
    want=""
    unknown=""
    for alts in $APT_WANTS; do
        alts=$(echo "$alts" | tr ',' ' ')
        have=0
        # shellcheck disable=SC2086
        for p in $alts; do if apt_installed "$p"; then have=1; break; fi; done
        [ "$have" = 1 ] && continue
        # shellcheck disable=SC2086
        if p=$(apt_pick $alts); then want="$want $p"; else unknown="$unknown ${alts%% *}"; fi
    done
}

deps_apt() {
    step "System libraries (apt)"
    apt_missing
    if [ -z "$want" ] && [ -z "$unknown" ]; then
        say "  all there"
        return 0
    fi
    if [ -n "$SUDO" ] && command -v sudo >/dev/null 2>&1; then
        say "  to install:$want$unknown — sudo may ask for your password."
    fi
    as_root apt-get update -qq || { deps_note="apt-get update failed"; return 1; }
    if ! apt_pick libllvm14 libllvm14t64 >/dev/null; then
        # Ubuntu 20.04 (focal) and other older releases: LLVM's own repository.
        codename=$(. /etc/os-release 2>/dev/null; echo "${VERSION_CODENAME:-}")
        if [ -n "$codename" ]; then
            say "  LLVM 14 isn't in this release's archive: adding apt.llvm.org ($codename)"
            for p in ca-certificates gnupg; do apt_installed "$p" || as_root apt-get install -y -qq --no-install-recommends "$p" >/dev/null; done
            curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key | gpg --dearmor > "$tmpdir/llvm.gpg"
            as_root install -m 644 "$tmpdir/llvm.gpg" /usr/share/keyrings/llvm-archive-keyring.gpg
            echo "deb [signed-by=/usr/share/keyrings/llvm-archive-keyring.gpg] https://apt.llvm.org/${codename}/ llvm-toolchain-${codename}-14 main" > "$tmpdir/llvm-14.list"
            as_root install -m 644 "$tmpdir/llvm-14.list" /etc/apt/sources.list.d/llvm-14.list
            as_root apt-get update -qq
        fi
    fi
    apt_missing
    if [ -n "$unknown" ]; then
        deps_note="no package for:$unknown"
        warn "no package for:$unknown"
    fi
    [ -n "$want" ] || return 0
    say "  installing:$want"
    # shellcheck disable=SC2086
    as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends $want >/dev/null \
        || { deps_note="apt-get install failed:$want"; return 1; }
    say "  done"
}

deps_brew() {
    step "System libraries (Homebrew)"
    want=""
    for p in llvm@14 bdw-gc openssl@3 sdl2; do
        brew list --formula "$p" >/dev/null 2>&1 || want="$want $p"
    done
    if [ -z "$want" ]; then say "  all there"; return 0; fi
    say "  installing:$want"
    # shellcheck disable=SC2086
    brew install $want || { deps_note="brew install failed:$want"; return 1; }
}

if [ "$INSTALL_DEPS" = "1" ]; then
    if [ "$os" = "linux" ] && command -v apt-get >/dev/null 2>&1; then
        deps_apt || true
    elif [ "$os" = "darwin" ] && command -v brew >/dev/null 2>&1; then
        deps_brew || true
    elif [ "$os" = "darwin" ]; then
        deps_note="Homebrew not found: install it (https://brew.sh), then: brew install llvm@14 bdw-gc openssl@3 sdl2"
    else
        deps_note="not apt: install LLVM 14 (libLLVM-14.so.1), the Boehm GC (libgc.so.1) and OpenSSL 3 with your package manager"
    fi
fi

# --- 2. Download, verify, unpack --------------------------------------------
step "Quirk ${version}"
if [ -n "${QUIRK_INSTALL_TARBALL:-}" ]; then
    cp "$QUIRK_INSTALL_TARBALL" "$tmpdir/quirk.tar.gz"
# A 404 on macOS happens when the requested tag was cut before v1.3 (the
# first release with darwin tarballs). Print the source-build escape
# hatch instead of dying with a cryptic curl error.
elif ! curl -fSL --progress-bar "$url" -o "$tmpdir/quirk.tar.gz"; then
    if [ "$os" = "darwin" ]; then
        say ""
        say "No prebuilt macOS tarball for ${tag} — first macOS tarballs ship in v1.3."
        say "Either pin --version=v1.3.0 (or later) or build from source:"
        say "  brew install llvm@14 bdw-gc openssl@3"
        say "  git clone https://github.com/${QUIRK_REPO}.git"
        say "  cd quirk/quirk-compiler"
        say "  LLVM_CONFIG=\$(brew --prefix llvm@14)/bin/llvm-config make"
        say "  export QUIRK_HOME=\$(pwd) PATH=\$QUIRK_HOME/bin:\$PATH"
    else
        say "Download failed: $url" >&2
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
if [ -z "${QUIRK_INSTALL_TARBALL:-}" ] && [ -n "$sha_cmd" ] \
   && curl -fsSL "$url.sha256" -o "$tmpdir/quirk.tar.gz.sha256" 2>/dev/null; then
    expected=$(awk '{print $1}' "$tmpdir/quirk.tar.gz.sha256")
    actual=$($sha_cmd "$tmpdir/quirk.tar.gz" | awk '{print $1}')
    if [ "$expected" != "$actual" ]; then
        say "Checksum mismatch! expected $expected got $actual" >&2
        exit 1
    fi
    say "  checksum ok"
fi

tar xzf "$tmpdir/quirk.tar.gz" -C "$tmpdir"
mkdir -p "$INSTALL_DIR"
# Use cp -R + delete-overwrite to handle reinstalls cleanly.
# `$INSTALL_DIR/libs` is removed for users migrating from pre-1.0.8 — the
# tarball now ships `packages/` and a leftover `libs/` would shadow it via
# the legacy-fallback lookup in the resolver.
rm -rf "$INSTALL_DIR/bin" "$INSTALL_DIR/lib" "$INSTALL_DIR/libs" "$INSTALL_DIR/packages"
cp -R "$tmpdir/$pkg/." "$INSTALL_DIR/"
chmod +x "$INSTALL_DIR/bin/quirk"
say "  unpacked into $INSTALL_DIR"

# --- 3. Shell profile -------------------------------------------------------
# The two lines, once, in the profile of the shell you use (rustup-style).
# Already there (a reinstall, or added by hand): left as they are.
profile_lines() {
    if [ "$1" = fish ]; then
        printf 'set -gx QUIRK_HOME "%s"\nfish_add_path -g "$QUIRK_HOME/bin"\n' "$INSTALL_DIR"
    else
        printf 'export QUIRK_HOME="%s"\nexport PATH="$QUIRK_HOME/bin:$PATH"\n' "$INSTALL_DIR"
    fi
}
# Whether the profile already names the install dir: as a path, or as
# $HOME/… / ${HOME}/… / ~/… (written by hand, or by an older installer).
profile_has_quirk() {
    grep -qF "$INSTALL_DIR" "$1" && return 0
    case "$INSTALL_DIR" in
        "$HOME"/*)
            rest=${INSTALL_DIR#"$HOME"/}
            grep -qF -e "\$HOME/$rest" -e "\${HOME}/$rest" -e "~/$rest" "$1" && return 0 ;;
    esac
    return 1
}
shell_name=$(basename "${SHELL:-sh}")
case "$shell_name" in
    zsh)  profile="${ZDOTDIR:-$HOME}/.zshrc" ;;
    bash) if [ "$os" = darwin ]; then profile="$HOME/.bash_profile"; else profile="$HOME/.bashrc"; fi ;;
    fish) profile="${XDG_CONFIG_HOME:-$HOME/.config}/fish/conf.d/quirk.fish" ;;
    *)    profile="$HOME/.profile" ;;
esac
step "Shell profile"
if [ "$MODIFY_PATH" != "1" ]; then
    say "  skipped (--no-modify-path); to use quirk, add to your profile:"
    profile_lines "$shell_name" | sed 's/^/      /'
elif [ -f "$profile" ] && profile_has_quirk "$profile"; then
    say "  $profile already sets it up"
else
    mkdir -p "$(dirname "$profile")"
    { printf '\n# Quirk (install.sh)\n'; profile_lines "$shell_name"; } >> "$profile"
    say "  added QUIRK_HOME and PATH to $profile"
fi

# --- 4. Check ---------------------------------------------------------------
step "Check"
check_ok=1
missing=""
if [ "$os" = "linux" ] && command -v ldd >/dev/null 2>&1; then
    missing=$(ldd "$INSTALL_DIR/bin/quirk" "$INSTALL_DIR/bin/runtime.so" 2>/dev/null \
              | awk '/not found/{print $1}' | sort -u)
fi
if [ -n "$missing" ]; then
    check_ok=0
    warn "missing system libraries — quirk won't start until they're installed:"
    for lib in $missing; do
        case "$lib" in
            libLLVM-14*) hint="LLVM 14 (Debian / Ubuntu: libllvm14, on 24.04 libllvm14t64 — on 20.04 from apt.llvm.org)" ;;
            libgc.so*)   hint="Boehm GC (Debian / Ubuntu: libgc1, on 20.04 libgc1c2; Fedora: gc)" ;;
            *)           hint="" ;;
        esac
        warn "    $lib  ${hint}"
    done
else
    printf 'define main() -> void { print("ok") }\n' > "$tmpdir/check.quirk"
    if out=$(QUIRK_HOME="$INSTALL_DIR" QUIRK_NO_UPDATE_CHECK=1 "$INSTALL_DIR/bin/quirk" "$tmpdir/check.quirk" 2>&1) \
       && [ "$out" = "ok" ]; then
        say "  $("$INSTALL_DIR/bin/quirk" --version) runs"
    else
        check_ok=0
        warn "quirk didn't run a test program:"
        printf '%s\n' "$out" | sed 's/^/      /' >&2
    fi
fi
# OpenSSL is loaded when first used (7.99.0+), so ldd doesn't list it.
if [ "$os" = "linux" ] && command -v ldconfig >/dev/null 2>&1 \
   && ! ldconfig -p 2>/dev/null | grep -qE 'libssl\.so\.(3|1\.1) '; then
    warn "OpenSSL not found — needed for hashes, secure random and https:"
    warn "    Debian / Ubuntu: sudo apt install libssl3   (24.04: libssl3t64; 20.04: libssl1.1)"
fi
if [ "$os" = "linux" ]; then
    tools=""
    command -v llc-14 >/dev/null 2>&1 || command -v llc >/dev/null 2>&1 || tools="$tools llc-14"
    command -v gcc >/dev/null 2>&1 || tools="$tools gcc"
    if [ -n "$tools" ]; then
        warn "to build executables (quirk -o), not found:$tools"
        warn "    Debian / Ubuntu: sudo apt install llvm-14 gcc libgc-dev"
    fi
fi
[ -z "$deps_note" ] || warn "system libraries: $deps_note"
if [ "$check_ok" != "1" ]; then
    say "  See https://github.com/${QUIRK_REPO}/blob/main/INSTALL.md#requirements"
fi

# --- VSCode extension (opt-in) ----------------------------------------------
# Off by default — a `curl | sh` installer that silently mutates the user's
# IDE would be a surprise. Opt-in with --with-extension (or
# INSTALL_EXTENSION=1). Only fires when the `code` CLI is on PATH; set
# --code-cmd=codium / cursor / … for another editor.
CODE_CMD="${CODE_CMD:-code}"

install_quirk_extension() {
    if ! command -v "$CODE_CMD" >/dev/null 2>&1; then
        say "--with-extension was given, but '$CODE_CMD' is not on PATH — skipping."
        say "  (Pass --code-cmd=codium / --code-cmd=cursor / etc. for another editor.)"
        return 0
    fi
    # The releases endpoint lists newest-first; only `vscode-v*` releases
    # carry .vsix assets, so the first .vsix we find IS the latest extension.
    vsix_url=$(curl -fsSL "https://api.github.com/repos/${QUIRK_REPO}/releases" 2>/dev/null \
               | grep -oE 'https://[^"]+\.vsix' | head -n 1)
    if [ -z "$vsix_url" ]; then
        say "Couldn't locate a published Quirk VSCode extension. Skipping."
        return 0
    fi
    step "VS Code extension ($CODE_CMD)"
    vsix_path="$tmpdir/quirk.vsix"
    if ! curl -fsSL "$vsix_url" -o "$vsix_path"; then
        say "Extension download failed; skipping."
        return 0
    fi
    "$CODE_CMD" --install-extension "$vsix_path" || {
        say "Extension install failed. You can install it manually later:"
        say "    $CODE_CMD --install-extension $vsix_url"
    }
}

if [ "${INSTALL_EXTENSION:-0}" = "1" ]; then
    install_quirk_extension
fi

echo
if [ "$check_ok" = "1" ]; then
    say "Quirk ${version} is installed."
else
    say "Quirk ${version} is unpacked, but doesn't run yet: see above."
fi
if [ "$MODIFY_PATH" = "1" ]; then
    say "Open a new terminal (or run: . \"$profile\"), then:  quirk --version"
fi
if [ "${INSTALL_EXTENSION:-0}" != "1" ]; then
    say "VS Code extension: add --with-extension  (curl … | sh -s -- --with-extension)"
fi
[ "$check_ok" = "1" ]
