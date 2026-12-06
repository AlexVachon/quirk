// OpenSSL, on Linux, loaded when first used instead of linked in: whichever
// of OpenSSL 3 (Ubuntu 22.04+, Debian 12+, Fedora) or 1.1 (Ubuntu 20.04,
// Debian 11) the machine has. Linking named one soname, the build machine's,
// so a runtime.so built on Ubuntu 20.04 (for its old glibc) needed
// libssl.so.1.1 and wouldn't load on any newer distro. Every function used
// here has the same signature and ABI in 1.1 and 3 (the structs are opaque;
// the constants passed to the ctrl calls are the same).
//
// How: each name becomes a call through a pointer resolved once (dlsym), by
// a macro defined after every OpenSSL header is included (so the headers'
// own declarations, and their macros — SSL_library_init(),
// SSL_CTX_set_min_proto_version(), … — expand to these names, then to the
// pointers). A program without OpenSSL runs; the first hash / TLS / random
// call raises a RuntimeError that says what to install.
//
// macOS and Windows still link OpenSSL (Homebrew's / the build's own).
#ifndef QUIRK_OPENSSL_LOAD_H
#define QUIRK_OPENSSL_LOAD_H

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/md5.h>
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>

#if defined(__linux__)
#include <dlfcn.h>
#include <pthread.h>

extern void quirk_throw_exception(const char* type_name, const char* message);

// X(library, name): every OpenSSL function the runtime calls.
#define QSSL_FUNCS(X)                                                        \
    X(ssl, OPENSSL_init_ssl) X(ssl, SSL_CTX_new) X(ssl, TLS_client_method)   \
    X(ssl, SSL_CTX_ctrl) X(ssl, SSL_CTX_set_verify)                          \
    X(ssl, SSL_CTX_set_default_verify_paths) X(ssl, SSL_new) X(ssl, SSL_ctrl) \
    X(ssl, SSL_set1_host) X(ssl, SSL_set_fd) X(ssl, SSL_connect)             \
    X(ssl, SSL_free) X(ssl, SSL_shutdown) X(ssl, SSL_get_fd)                 \
    X(ssl, SSL_write) X(ssl, SSL_pending) X(ssl, SSL_read)                   \
    X(crypto, OPENSSL_init_crypto) X(crypto, EVP_MD_CTX_new)                 \
    X(crypto, EVP_MD_CTX_free) X(crypto, EVP_DigestInit_ex)                  \
    X(crypto, EVP_DigestUpdate) X(crypto, EVP_DigestFinal_ex)                \
    X(crypto, EVP_md5) X(crypto, EVP_sha1) X(crypto, EVP_sha256)             \
    X(crypto, EVP_sha512) X(crypto, HMAC) X(crypto, RAND_bytes)              \
    X(crypto, CRYPTO_memcmp) X(crypto, EVP_EncodeBlock)                      \
    X(crypto, EVP_DecodeBlock) X(crypto, EVP_PBE_scrypt)

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"   // (HMAC, under OpenSSL 3 headers)
#define QSSL_PTR(lib, name) static __typeof__(&name) q_##name;
QSSL_FUNCS(QSSL_PTR)
#pragma GCC diagnostic pop

static pthread_once_t qssl_once = PTHREAD_ONCE_INIT;
static int qssl_ok = 0;

static void qssl_load(void) {
    // A libssl and the libcrypto of the same version (3 first: the one
    // getting security fixes), else the unversioned dev symlink.
    static const char* versions[] = { ".3", ".1.1", "" };
    void* ssl = NULL;
    void* crypto = NULL;
    for (size_t i = 0; i < sizeof versions / sizeof versions[0] && !ssl; i++) {
        char name[32];
        snprintf(name, sizeof name, "libcrypto.so%s", versions[i]);
        crypto = dlopen(name, RTLD_NOW | RTLD_GLOBAL);
        if (!crypto) continue;
        snprintf(name, sizeof name, "libssl.so%s", versions[i]);
        ssl = dlopen(name, RTLD_NOW | RTLD_GLOBAL);
        if (!ssl) { dlclose(crypto); crypto = NULL; }
    }
    if (!ssl) return;
    int ok = 1;
#define QSSL_SYM(lib, name) \
    *(void**)&q_##name = dlsym(lib, #name); if (!q_##name) ok = 0;
    QSSL_FUNCS(QSSL_SYM)
#undef QSSL_SYM
    qssl_ok = ok;
}

// 0 once loaded; else raises (a RuntimeError that says what to install).
static int qssl_need(void) {
    pthread_once(&qssl_once, qssl_load);
    if (!qssl_ok)
        quirk_throw_exception("RuntimeError",
            "OpenSSL not found (needed for hashes, secure random and TLS): "
            "install libssl3 (Debian / Ubuntu 22.04+; Fedora: openssl-libs) or libssl1.1");
    return 0;
}

#define OPENSSL_init_ssl                  (qssl_need(), q_OPENSSL_init_ssl)
#define SSL_CTX_new                       (qssl_need(), q_SSL_CTX_new)
#define TLS_client_method                 (qssl_need(), q_TLS_client_method)
#define SSL_CTX_ctrl                      (qssl_need(), q_SSL_CTX_ctrl)
#define SSL_CTX_set_verify                (qssl_need(), q_SSL_CTX_set_verify)
#define SSL_CTX_set_default_verify_paths  (qssl_need(), q_SSL_CTX_set_default_verify_paths)
#define SSL_new                           (qssl_need(), q_SSL_new)
#define SSL_ctrl                          (qssl_need(), q_SSL_ctrl)
#define SSL_set1_host                     (qssl_need(), q_SSL_set1_host)
#define SSL_set_fd                        (qssl_need(), q_SSL_set_fd)
#define SSL_connect                       (qssl_need(), q_SSL_connect)
#define SSL_free                          (qssl_need(), q_SSL_free)
#define SSL_shutdown                      (qssl_need(), q_SSL_shutdown)
#define SSL_get_fd                        (qssl_need(), q_SSL_get_fd)
#define SSL_write                         (qssl_need(), q_SSL_write)
#define SSL_pending                       (qssl_need(), q_SSL_pending)
#define SSL_read                          (qssl_need(), q_SSL_read)
#define OPENSSL_init_crypto               (qssl_need(), q_OPENSSL_init_crypto)
#define EVP_MD_CTX_new                    (qssl_need(), q_EVP_MD_CTX_new)
#define EVP_MD_CTX_free                   (qssl_need(), q_EVP_MD_CTX_free)
#define EVP_DigestInit_ex                 (qssl_need(), q_EVP_DigestInit_ex)
#define EVP_DigestUpdate                  (qssl_need(), q_EVP_DigestUpdate)
#define EVP_DigestFinal_ex                (qssl_need(), q_EVP_DigestFinal_ex)
#define EVP_md5                           (qssl_need(), q_EVP_md5)
#define EVP_sha1                          (qssl_need(), q_EVP_sha1)
#define EVP_sha256                        (qssl_need(), q_EVP_sha256)
#define EVP_sha512                        (qssl_need(), q_EVP_sha512)
#define HMAC                              (qssl_need(), q_HMAC)
#define RAND_bytes                        (qssl_need(), q_RAND_bytes)
#define CRYPTO_memcmp                     (qssl_need(), q_CRYPTO_memcmp)
#define EVP_EncodeBlock                   (qssl_need(), q_EVP_EncodeBlock)
#define EVP_DecodeBlock                   (qssl_need(), q_EVP_DecodeBlock)
#define EVP_PBE_scrypt                    (qssl_need(), q_EVP_PBE_scrypt)
#endif  // __linux__

#endif  // QUIRK_OPENSSL_LOAD_H
