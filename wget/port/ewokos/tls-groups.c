/* TLS key-share policy for the wget port.
 *
 * The SDK wolfSSL enables WOLFSSL_HAVE_MLKEM, so a default TLS 1.3
 * ClientHello offers the X25519MLKEM768 hybrid share and grows to
 * ~1.8KB (two TCP segments). On the tested WAN, middleboxes silently
 * drop such oversized hellos: the handshake stalls in WANT_READ until
 * timeout, while classical hellos (TLS 1.2, or TLS 1.3 with X25519
 * only) complete normally against the same servers.
 *
 * Wrap wolfSSL_CTX_new to offer classical groups only, matching what
 * non-PQC browsers send. Port-local: upstream and the SDK wolfSSL
 * configuration stay untouched.
 *
 * Linked with --wrap=wolfSSL_CTX_new.
 */

#include <wolfssl/ssl.h>

WOLFSSL_CTX *__real_wolfSSL_CTX_new(WOLFSSL_METHOD *method);

WOLFSSL_CTX *__wrap_wolfSSL_CTX_new(WOLFSSL_METHOD *method)
{
    WOLFSSL_CTX *ctx = __real_wolfSSL_CTX_new(method);
    if (ctx != NULL) {
        int groups[] = {
            WOLFSSL_ECC_X25519,
            WOLFSSL_ECC_SECP256R1,
            WOLFSSL_ECC_SECP384R1
        };
        wolfSSL_CTX_set_groups(ctx, groups, 3);
    }
    return ctx;
}