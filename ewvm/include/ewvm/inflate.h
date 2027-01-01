/* gzip / DEFLATE decoder used to unpack compressed arm64 kernel images
 * (raw Image.gz and the compressed payload of EFI zboot kernels). */
#ifndef EWVM_INFLATE_H
#define EWVM_INFLATE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Decompresses a gzip (RFC 1952) stream from [in, in+inlen).  On success
 * returns 0 and stores a malloc'd buffer in *out (caller frees) with the
 * uncompressed size in *outlen.  Returns -1 on malformed input/oom. */
int ewvm_gunzip(const uint8_t* in, size_t inlen, uint8_t** out,
		uint64_t* outlen);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_INFLATE_H */
