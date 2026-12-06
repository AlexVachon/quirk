#!/bin/bash
# Run the release tarball built in the test job (Ubuntu 20.04) on a newer
# distro, as a user of install.sh would: with only the run-time libraries
# INSTALL.md lists. The build's glibc is old on purpose; what can break on a
# newer system is a library it needs that the system doesn't have (7.98.0's
# runtime.so needed libssl.so.1.1: Ubuntu 22.04+ / Debian 12+ have only 3).
#
# Usage (inside a ubuntu:24.04 / debian:12 container, as root):
#   tools/check_distro.sh <quirk-X.Y.Z-linux-x86_64.tar.gz>
set -euo pipefail

tarball=${1:?usage: check_distro.sh <tarball>}
export DEBIAN_FRONTEND=noninteractive
fail() { echo "::error::$*"; exit 1; }
. /etc/os-release
echo "── $PRETTY_NAME"

apt-get update -qq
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

work=$(mktemp -d)
cat > "$work/hello.quirk" <<'EOF'
define main() -> void { print("hello from " + "quirk") }
EOF
[ "$(quirk "$work/hello.quirk")" = "hello from quirk" ] || fail "hello didn't run"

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
out=$(quirk "$work/tls.quirk")
echo "$out"
[ "$out" = "true false
2d93cbc1be167bcb1637a4a23cbff01a7878f0c50ee833954ea5221bb1b8c628
200" ] || fail "scrypt / HMAC / TLS with OpenSSL 3"
echo "── ok on $PRETTY_NAME"
