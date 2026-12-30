/* whash.h — message digests (MD5, SHA-1, SHA-256, SHA-512), HMAC-SHA256,
 * hex and base64 helpers for WakaWaka. Plain C99, no global state. */
#ifndef WAKA_WHASH_H
#define WAKA_WHASH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void whash_md5(const void *data, size_t len, uint8_t out[16]);
void whash_sha1(const void *data, size_t len, uint8_t out[20]);
void whash_sha256(const void *data, size_t len, uint8_t out[32]);
void whash_sha512(const void *data, size_t len, uint8_t out[64]);
void whash_hmac_sha256(const void *key, size_t klen, const void *msg, size_t mlen,
                       uint8_t out[32]);
/* writes 2*len lowercase hex chars + NUL */
void whash_hex(const uint8_t *in, size_t len, char *out);
/* out needs 4*((len+2)/3)+1 bytes; returns length, NUL-terminates */
size_t whash_b64_encode(const void *in, size_t len, char *out);
/* Decode standard or url-safe base64; ignores whitespace, tolerates missing
 * padding. Returns decoded length or (size_t)-1 on invalid input.
 * out needs len*3/4+3 bytes. */
size_t whash_b64_decode(const char *in, size_t len, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif
