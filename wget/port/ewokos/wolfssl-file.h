/* wolfssl-file.h -- OpenSSL file-loading APIs missing from the EwokOS SDK
   wolfSSL, which is built with NO_FILESYSTEM.  wget's src/openssl.c calls
   these unconditionally; the implementations in wolfssl-file.c read the
   files with stdio and hand the bytes to wolfSSL's buffer APIs.

   Included from preinclude.h so the declarations are visible in every
   translation unit (openssl.c gets them before its openssl/ssl.h include).
   The struct tags are forward-declared here; wolfssl's own headers define
   them later (identical typedefs are legal C11). */

#ifndef WGET_EWOKOS_WOLFSSL_FILE_H
#define WGET_EWOKOS_WOLFSSL_FILE_H

typedef struct WOLFSSL_CTX WOLFSSL_CTX;

/* X509_FILETYPE_PEM / X509_FILETYPE_ASN1 (== WOLFSSL_FILETYPE_*). */
int SSL_CTX_load_verify_locations (WOLFSSL_CTX *ctx, const char *file,
                                   const char *dir);
int SSL_CTX_use_certificate_file (WOLFSSL_CTX *ctx, const char *file,
                                  int format);
int SSL_CTX_use_PrivateKey_file (WOLFSSL_CTX *ctx, const char *file,
                                 int format);

#endif /* WGET_EWOKOS_WOLFSSL_FILE_H */