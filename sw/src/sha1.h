#ifndef CHD_ACCEL_SHA1_H
#define CHD_ACCEL_SHA1_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	uint32_t state[5];
	uint64_t bitcount;
	uint8_t  buf[64];
	size_t   buflen;
} sha1_ctx_t;

void sha1_init(sha1_ctx_t *ctx);
void sha1_update(sha1_ctx_t *ctx, const uint8_t *data, size_t len);
void sha1_final(sha1_ctx_t *ctx, uint8_t digest[20]);
void sha1_oneshot(const uint8_t *data, size_t len, uint8_t digest[20]);
void sha1_to_hex(const uint8_t digest[20], char hex_out[41]);

#ifdef __cplusplus
}
#endif

#endif
