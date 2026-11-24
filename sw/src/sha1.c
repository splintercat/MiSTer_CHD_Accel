#include "sha1.h"

#include <stdio.h>
#include <string.h>

static inline uint32_t rol32(uint32_t v, int n) {
	return (v << n) | (v >> (32 - n));
}

static void sha1_transform(uint32_t state[5], const uint8_t block[64]) {
	uint32_t w[80];
	for (int i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[i * 4 + 0] << 24) |
		       ((uint32_t)block[i * 4 + 1] << 16) |
		       ((uint32_t)block[i * 4 + 2] << 8)  |
		       ((uint32_t)block[i * 4 + 3]);
	}
	for (int i = 16; i < 80; i++) {
		w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	}

	uint32_t a = state[0];
	uint32_t b = state[1];
	uint32_t c = state[2];
	uint32_t d = state[3];
	uint32_t e = state[4];

	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | ((~b) & d);
			k = 0x5A827999U;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1U;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDCU;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6U;
		}
		uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = rol32(b, 30);
		b = a;
		a = tmp;
	}

	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
}

void sha1_init(sha1_ctx_t *ctx) {
	ctx->state[0] = 0x67452301U;
	ctx->state[1] = 0xEFCDAB89U;
	ctx->state[2] = 0x98BADCFEU;
	ctx->state[3] = 0x10325476U;
	ctx->state[4] = 0xC3D2E1F0U;
	ctx->bitcount = 0;
	ctx->buflen   = 0;
}

void sha1_update(sha1_ctx_t *ctx, const uint8_t *data, size_t len) {
	if (!len) return;
	ctx->bitcount += (uint64_t)len * 8ULL;

	if (ctx->buflen > 0) {
		size_t need = 64 - ctx->buflen;
		size_t take = (len < need) ? len : need;
		memcpy(ctx->buf + ctx->buflen, data, take);
		ctx->buflen += take;
		data += take;
		len  -= take;
		if (ctx->buflen == 64) {
			sha1_transform(ctx->state, ctx->buf);
			ctx->buflen = 0;
		}
	}

	while (len >= 64) {
		sha1_transform(ctx->state, data);
		data += 64;
		len  -= 64;
	}

	if (len > 0) {
		memcpy(ctx->buf, data, len);
		ctx->buflen = len;
	}
}

void sha1_final(sha1_ctx_t *ctx, uint8_t digest[20]) {
	uint64_t bits = ctx->bitcount;
	uint8_t pad = 0x80;
	sha1_update(ctx, &pad, 1);
	uint8_t zero = 0x00;
	while (ctx->buflen != 56) {
		sha1_update(ctx, &zero, 1);
	}
	uint8_t len_be[8];
	for (int i = 0; i < 8; i++) {
		len_be[i] = (uint8_t)(bits >> (56 - i * 8));
	}
	sha1_update(ctx, len_be, 8);

	for (int i = 0; i < 5; i++) {
		digest[i * 4 + 0] = (uint8_t)(ctx->state[i] >> 24);
		digest[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
		digest[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
		digest[i * 4 + 3] = (uint8_t)(ctx->state[i]);
	}
}

void sha1_oneshot(const uint8_t *data, size_t len, uint8_t digest[20]) {
	sha1_ctx_t ctx;
	sha1_init(&ctx);
	sha1_update(&ctx, data, len);
	sha1_final(&ctx, digest);
}

void sha1_to_hex(const uint8_t digest[20], char hex_out[41]) {
	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < 20; i++) {
		hex_out[i * 2 + 0] = hex[digest[i] >> 4];
		hex_out[i * 2 + 1] = hex[digest[i] & 0x0F];
	}
	hex_out[40] = '\0';
}
