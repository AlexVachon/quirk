#!/bin/bash
# Run what the test job built (on Ubuntu 20.04) on a newer distro, as a user
# would, each in a fresh container:
#
#   <tarball>     as install.sh installs it, with only the run-time libraries
#                 INSTALL.md lists. The build's glibc is old on purpose; what
#                 can break is a library it needs that the system doesn't
#                 have (7.98.0's runtime.so needed libssl.so.1.1: Ubuntu
#                 22.04+ / Debian 12+ have only 3).
#   --deb <deb>   the .deb (tools/package_deb.sh) installed with apt, which
#                 must bring what it needs by itself; run from /usr/bin with
#                 no QUIRK_HOME; apt remove leaves nothing.
#
# Usage (inside a ubuntu:24.04 / debian:12 container, as root):
#   tools/check_distro.sh <quirk-X.Y.Z-linux-x86_64.tar.gz>
#   tools/check_distro.sh --deb <quirk_X.Y.Z_amd64.deb>
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
fail() { echo "::error::$*"; exit 1; }
. /etc/os-release
echo "── $PRETTY_NAME"

work=$(mktemp -d)
cat > "$work/hello.quirk" <<'EOF'
define main() -> void { print("hello from " + "quirk") }
EOF
cat > "$work/crypto.quirk" <<'EOF'
use crypto
define main() -> void {
    try {
        print(crypto.sha256("abc"))
    } catch (e: RuntimeError) {
        print("raised: " + e.message)
    }
}
EOF
cat > "$work/tls.quirk" <<'EOF'
use crypto
use net.http
define main() -> void {
    h := crypto.hash_password("pw")
    print(crypto.verify_password("pw", h), crypto.verify_password("no", h))
    print(crypto.hmac_sha256("key", "msg"))
    print(http.get("https://example.com").status_code)
}
EOF
TLS_OUT="true false
2d93cbc1be167bcb1637a4a23cbff01a7878f0c50ee833954ea5221bb1b8c628
200"

apt-get update -qq

if [ "${1:-}" = "--deb" ]; then
    deb=$(readlink -f "${2:?usage: check_distro.sh --deb <deb>}")
    echo "── the .deb, with apt (nothing installed before it)"
    apt-get install -y -qq "$deb" >/dev/null
    dpkg -l | awk '/^ii/ && /quirk|libllvm14|libgc1|libssl|llvm-14 / {print "   ", $2, $3}'
    unset QUIRK_HOME
    export PATH=/usr/bin:/bin HOME=$(mktemp -d)
    cd "$HOME"
    [ "$(command -v quirk)" = /usr/bin/quirk ] || fail "quirk isn't /usr/bin/quirk"
    quirk --version
    [ "$(quirk "$work/hello.quirk")" = "hello from quirk" ] || fail ".deb: hello didn't run"
    out=$(quirk "$work/tls.quirk")
    [ "$out" = "$TLS_OUT" ] || fail ".deb: scrypt / HMAC / TLS: $out"
    # -o: llc-14 / gcc / libgc-dev, recommended, came with it.
    quirk -o hello "$work/hello.quirk" || fail ".deb: quirk -o failed"
    [ "$(./hello)" = "hello from quirk" ] || fail ".deb: the -o executable"
    if out=$(quirk compiler install v1.0.0 2>&1); then fail ".deb: compiler install should refuse"; fi
    grep -q "installed with apt" <<<"$out" || fail ".deb: compiler install: $out"
    [ ! -e "$HOME/.quirk/bin" ] || fail ".deb: compiler install wrote ~/.quirk/bin"
    apt-get remove -y -qq quirk >/dev/null
    [ ! -e /usr/bin/quirk ] && [ ! -e /usr/lib/quirk ] || fail ".deb: apt remove left files"
    echo "── .deb ok on $PRETTY_NAME"
    exit 0
fi

tarball=${1:?usage: check_distro.sh <tarball> | --deb <deb>}
# What INSTALL.md lists, without OpenSSL at first. LLVM 14's package is
# libllvm14t64 from Ubuntu 24.04 (the 64-bit time_t rename).
apt-get install -y -qq --no-install-recommends libgc1 >/dev/null
apt-get install -y -qq --no-install-recommends libllvm14 >/dev/null 2>&1 \
    || apt-get install -y -qq --no-install-recommends libllvm14t64 >/dev/null
dpkg -l | awk '/^ii/ && /libllvm14|libgc1/ {print "   ", $2, $3}'

home=$(mktemp -d)
tar xzf "$tarball" -C "$home" --strip-components=1
export QUIRK_HOME=$home PATH=$home/bin:$PATH
missing=$(ldd "$home/bin/quirk" "$home/bin/runtime.so" | awk '/not found/{print $1}' | sort -u)
[ -z "$missing" ] || fail "missing libraries: $missing"
quirk --version
[ "$(quirk "$work/hello.quirk")" = "hello from quirk" ] || fail "hello didn't run"

# No OpenSSL yet: a program runs, the first hash says what to install.
if ldconfig -p | grep -q 'libssl\.so'; then
    echo "   (this image already has OpenSSL: skipping the without-OpenSSL check)"
else
    out=$(quirk "$work/crypto.quirk")
    echo "   $out"
    grep -q "OpenSSL not found" <<<"$out" || fail "without OpenSSL: expected the 'OpenSSL not found' error, got: $out"
fi

apt-get install -y -qq --no-install-recommends ca-certificates libssl3 >/dev/null 2>&1 \
    || apt-get install -y -qq --no-install-recommends ca-certificates libssl3t64 >/dev/null
out=$(quirk "$work/crypto.quirk")
[ "$out" = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" ] || fail "sha256 with OpenSSL 3: $out"
out=$(quirk "$work/tls.quirk")
echo "$out"
[ "$out" = "$TLS_OUT" ] || fail "scrypt / HMAC / TLS with OpenSSL 3"
echo "── tarball ok on $PRETTY_NAME"
