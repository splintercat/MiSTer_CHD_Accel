#define _GNU_SOURCE
#include "chd_writer.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "FLAC/stream_encoder.h"
#include "libchdr/cdrom.h"
#include "libchdr/chd.h"
#include "miniz.h"
#include "sha1.h"
#include "zstd.h"

// ============================================================================
// Big-endian helpers & CHD v5 constants
// ============================================================================

#define CHD_V5_HEADER_LEN    124U
#define CHD_MDFLAGS_CHECKSUM 0x01U

enum {
	COMP_TYPE_0     = 0,
	COMP_TYPE_1     = 1,
	COMP_TYPE_2     = 2,
	COMP_TYPE_3     = 3,
	COMP_NONE       = 4,
	COMP_SELF       = 5,
	COMP_PARENT     = 6,
	COMP_RLE_SMALL  = 7,
	COMP_RLE_LARGE  = 8,
	COMP_SELF_0     = 9,
	COMP_SELF_1     = 10,
	COMP_PARENT_SELF= 11,
	COMP_PARENT_0   = 12,
	COMP_PARENT_1   = 13
};

static void put_be16(uint8_t *p, uint16_t v) {
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v);
}

static void put_be24(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 16);
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v);
}

static void put_be32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)(v);
}

static void put_be48(uint8_t *p, uint64_t v) {
	p[0] = (uint8_t)(v >> 40);
	p[1] = (uint8_t)(v >> 32);
	p[2] = (uint8_t)(v >> 24);
	p[3] = (uint8_t)(v >> 16);
	p[4] = (uint8_t)(v >> 8);
	p[5] = (uint8_t)(v);
}

static void put_be64(uint8_t *p, uint64_t v) {
	p[0] = (uint8_t)(v >> 56);
	p[1] = (uint8_t)(v >> 48);
	p[2] = (uint8_t)(v >> 40);
	p[3] = (uint8_t)(v >> 32);
	p[4] = (uint8_t)(v >> 24);
	p[5] = (uint8_t)(v >> 16);
	p[6] = (uint8_t)(v >> 8);
	p[7] = (uint8_t)(v);
}

// 256-entry lookup table for CCITT CRC16 (0x1021)
static uint16_t s_crc16_tbl[256];
static int      s_crc_tables_ready = 0;

static void init_crc_tables(void) {
	if (s_crc_tables_ready) return;
	for (uint32_t i = 0; i < 256U; i++) {
		uint16_t c16 = (uint16_t)(i << 8);
		for (int b = 0; b < 8; b++) {
			c16 = (c16 & 0x8000U) ? (uint16_t)((c16 << 1) ^ 0x1021U) : (uint16_t)(c16 << 1);
		}
		s_crc16_tbl[i] = c16;
	}
	s_crc_tables_ready = 1;
}

// CCITT CRC16 (0x1021, init 0xFFFF) matching MAME/libchdr chd_crc16()
static uint16_t calc_crc16(const uint8_t *data, size_t len) {
	uint16_t crc = 0xFFFFU;
	for (size_t i = 0; i < len; i++) {
		crc = (uint16_t)((crc << 8) ^ s_crc16_tbl[((crc >> 8) ^ data[i]) & 0xFFU]);
	}
	return crc;
}

static const uint8_t s_cd_sync[12] = {
	0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
};

// ============================================================================
// Bitstream writer + CHD v5 canonical Huffman map encoder
// ============================================================================

typedef struct {
	uint8_t *buf;
	size_t   cap;
	size_t   len;
	uint32_t acc;
	int      bits;
} bitwriter_t;

static int bw_init(bitwriter_t *bw, size_t initial_cap) {
	if (initial_cap == 0) initial_cap = 4096;
	bw->buf  = (uint8_t *)malloc(initial_cap);
	bw->cap  = bw->buf ? initial_cap : 0;
	bw->len  = 0;
	bw->acc  = 0;
	bw->bits = 0;
	return bw->buf ? 0 : -1;
}

static void bw_free(bitwriter_t *bw) {
	free(bw->buf);
	bw->buf = NULL;
}

static int bw_reserve(bitwriter_t *bw, size_t extra) {
	if (extra > SIZE_MAX - bw->len) return -1;
	size_t need = bw->len + extra;
	if (need <= bw->cap) return 0;
	size_t ncap = (bw->cap == 0) ? 4096U : bw->cap;
	while (ncap < need) {
		if (ncap > SIZE_MAX / 2U) {
			ncap = need;
			break;
		}
		ncap *= 2U;
	}
	uint8_t *nb = (uint8_t *)realloc(bw->buf, ncap);
	if (!nb) return -1;
	bw->buf = nb;
	bw->cap = ncap;
	return 0;
}

static int bw_write(bitwriter_t *bw, uint32_t val, int nbits) {
	if (nbits == 0) return 0;
	if (bw_reserve(bw, 8) != 0) return -1;
	// Write MSB-first, supporting up to 32 bits
	if (nbits > 16) {
		int hi = nbits - 16;
		if (bw_write(bw, val >> 16, hi) != 0) return -1;
		nbits = 16;
		val  &= 0xFFFFU;
	}
	uint32_t mask = (1U << nbits) - 1U;
	bw->acc  = (bw->acc << nbits) | (val & mask);
	bw->bits += nbits;
	while (bw->bits >= 8) {
		bw->bits -= 8;
		bw->buf[bw->len++] = (uint8_t)((bw->acc >> bw->bits) & 0xFFU);
	}
	return 0;
}

static int bw_flush(bitwriter_t *bw) {
	if (bw->bits > 0) {
		if (bw_reserve(bw, 1) != 0) return -1;
		bw->buf[bw->len++] = (uint8_t)((bw->acc << (8 - bw->bits)) & 0xFFU);
		bw->bits = 0;
		bw->acc  = 0;
	}
	return 0;
}

// Build canonical Huffman codes for 16 symbols (maxbits = 8) matching libchdr
static void build_huff16(const uint32_t hist[16], uint8_t numbits[16], uint16_t bits[16]) {
	memset(numbits, 0, 16);
	memset(bits, 0, 16 * sizeof(uint16_t));

	int active = 0, last_sym = 0;
	for (int i = 0; i < 16; i++) {
		if (hist[i] > 0) {
			active++;
			last_sym = i;
		}
	}
	if (active == 0) {
		numbits[0] = 1;
		bits[0]    = 0;
		return;
	}
	if (active == 1) {
		numbits[last_sym] = 1;
		bits[last_sym]    = 0;
		return;
	}

	// Build Huffman tree (retry with halved weights if depth exceeds maxbits=8)
	uint32_t w[32];
	int left[32], right[32], used[32];
	int shift = 0;

	for (;;) {
		int n_nodes = 16;
		for (int i = 0; i < 16; i++) {
			if (hist[i] > 0) {
				uint32_t scaled = hist[i] >> shift;
				w[i]    = (scaled == 0) ? 1U : scaled;
				used[i] = 1;
			} else {
				w[i]    = 0;
				used[i] = 0;
			}
			left[i]  = -1;
			right[i] = -1;
		}

		int rem = active;
		int root = -1;
		while (rem > 1) {
			int a = -1, b = -1;
			for (int i = 0; i < n_nodes; i++) {
				if (!used[i]) continue;
				if (a < 0 || w[i] < w[a]) {
					b = a;
					a = i;
				} else if (b < 0 || w[i] < w[b]) {
					b = i;
				}
			}
			used[a] = 0;
			used[b] = 0;
			int p = n_nodes++;
			w[p]     = w[a] + w[b];
			left[p]  = a;
			right[p] = b;
			used[p]  = 1;
			root     = p;
			rem--;
		}

		// Compute depths via simple stack DFS
		int stack_node[32], stack_depth[32], sp = 0;
		int max_d = 0;
		stack_node[sp]  = root;
		stack_depth[sp] = 0;
		sp++;
		while (sp > 0) {
			sp--;
			int nd = stack_node[sp];
			int dp = stack_depth[sp];
			if (nd < 16) {
				numbits[nd] = (uint8_t)dp;
				if (dp > max_d) max_d = dp;
			} else {
				stack_node[sp]  = left[nd];
				stack_depth[sp] = dp + 1;
				sp++;
				stack_node[sp]  = right[nd];
				stack_depth[sp] = dp + 1;
				sp++;
			}
		}

		if (max_d <= 8) break;
		shift++;
		if (shift > 30) {
			// Fallback: uniform 4-bit codes for all 16 symbols (Kraft sum == 1)
			for (int i = 0; i < 16; i++) numbits[i] = 4;
			break;
		}
	}

	// Assign canonical codes identically to libchdr huffman_assign_canonical_codes()
	uint32_t bithisto[33];
	memset(bithisto, 0, sizeof(bithisto));
	for (int i = 0; i < 16; i++) {
		if (numbits[i] > 0) bithisto[numbits[i]]++;
	}
	uint32_t curstart = 0;
	for (int cl = 32; cl > 0; cl--) {
		uint32_t nextstart = (curstart + bithisto[cl]) >> 1;
		bithisto[cl] = curstart;
		curstart = nextstart;
	}
	for (int i = 0; i < 16; i++) {
		if (numbits[i] > 0) {
			bits[i] = (uint16_t)(bithisto[numbits[i]]++);
		}
	}
}

static int export_huff16_rle(bitwriter_t *bw, const uint8_t numbits[16]) {
	// For maxbits=8, each entry uses 4 bits; length 1 is escaped as two 1s (1, 1).
	for (int i = 0; i < 16; i++) {
		if (numbits[i] == 1) {
			if (bw_write(bw, 1, 4) != 0 || bw_write(bw, 1, 4) != 0) return -1;
		} else {
			if (bw_write(bw, numbits[i], 4) != 0) return -1;
		}
	}
	return 0;
}

static uint8_t bits_needed(uint32_t max_val) {
	uint8_t b = 0;
	while (max_val > 0) {
		b++;
		max_val >>= 1;
	}
	return (b == 0) ? 1 : b;
}

// ============================================================================
// FLAC encoder wrapper for CHD cdfl (raw FLAC frames, no 42-byte header)
// ============================================================================

typedef struct {
	uint8_t *dst;
	size_t   cap;
	size_t   len;
	int      overflow;
} flac_buf_t;

static FLAC__StreamEncoderWriteStatus flac_write_cb(
	const FLAC__StreamEncoder *encoder,
	const FLAC__byte buffer[],
	size_t bytes,
	uint32_t samples,
	uint32_t current_frame,
	void *client_data) {
	(void)encoder;
	(void)current_frame;
	flac_buf_t *fb = (flac_buf_t *)client_data;
	// Skip fLaC + STREAMINFO metadata headers (samples == 0); keep raw audio frames only
	if (samples == 0) return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
	if (fb->len + bytes > fb->cap) {
		fb->overflow = 1;
		return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
	}
	memcpy(fb->dst + fb->len, buffer, bytes);
	fb->len += bytes;
	return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

static uint32_t cdfl_blocksize(uint32_t audio_bytes) {
	uint32_t bs = audio_bytes / 4U;
	while (bs > CD_MAX_SECTOR_DATA) bs /= 2U;
	return bs;
}

static size_t encode_cdfl_hunk(FLAC__StreamEncoder *reusable_enc,
                               const uint8_t *hunk_raw, uint32_t frames,
                               uint8_t *dst, size_t dst_cap,
                               FLAC__int32 *pcm_scratch, uint8_t *sub_scratch,
                               const uint8_t *zero_sub_deflate, size_t zero_sub_deflate_len,
                               int sub_is_all_zero) {
	uint32_t total_samples = frames * (CD_MAX_SECTOR_DATA / 4U); // 588 stereo frames per CD sector
	uint32_t bs = cdfl_blocksize(frames * CD_MAX_SECTOR_DATA);

	// Convert CHD big-endian 16-bit stereo PCM into interleaved FLAC__int32 samples
	size_t out_idx = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
	for (uint32_t f = 0; f < frames; f++) {
		const uint8_t *sec = hunk_raw + f * CD_FRAME_SIZE;
		FLAC__int32 *dst_pcm = pcm_scratch + out_idx;
		// 2352 bytes = 147 * 16 bytes (exact): swap BE16 -> LE16 and widen to int32
		for (uint32_t i = 0; i < CD_MAX_SECTOR_DATA; i += 16) {
			uint8x16_t raw = vld1q_u8(sec + i);
			int16x8_t  s16 = vreinterpretq_s16_u8(vrev16q_u8(raw));
			vst1q_s32(dst_pcm,     vmovl_s16(vget_low_s16(s16)));
			vst1q_s32(dst_pcm + 4, vmovl_s16(vget_high_s16(s16)));
			dst_pcm += 8;
		}
		out_idx += CD_MAX_SECTOR_DATA / 2U;
		if (!sub_is_all_zero) {
			memcpy(sub_scratch + f * CD_MAX_SUBCODE_DATA,
			       sec + CD_MAX_SECTOR_DATA, CD_MAX_SUBCODE_DATA);
		}
	}
#else
	for (uint32_t f = 0; f < frames; f++) {
		const uint8_t *sec = hunk_raw + f * CD_FRAME_SIZE;
		for (uint32_t i = 0; i < CD_MAX_SECTOR_DATA; i += 2) {
			int16_t s = (int16_t)(((uint16_t)sec[i] << 8) | (uint16_t)sec[i + 1]);
			pcm_scratch[out_idx++] = (FLAC__int32)s;
		}
		if (!sub_is_all_zero) {
			memcpy(sub_scratch + f * CD_MAX_SUBCODE_DATA,
			       sec + CD_MAX_SECTOR_DATA, CD_MAX_SUBCODE_DATA);
		}
	}
#endif

	int owned = 0;
	FLAC__StreamEncoder *enc = reusable_enc;
	if (!enc) {
		enc = FLAC__stream_encoder_new();
		if (!enc) return 0;
		owned = 1;
	}

	FLAC__stream_encoder_set_channels(enc, 2);
	FLAC__stream_encoder_set_bits_per_sample(enc, 16);
	FLAC__stream_encoder_set_sample_rate(enc, 44100);
	FLAC__stream_encoder_set_blocksize(enc, bs);
	FLAC__stream_encoder_set_compression_level(enc, 2); // fast fixed+mid/side fallback on ARM
	FLAC__stream_encoder_set_do_mid_side_stereo(enc, true);
	FLAC__stream_encoder_set_verify(enc, false);

	flac_buf_t fb = { dst, dst_cap, 0, 0 };
	FLAC__StreamEncoderInitStatus ist = FLAC__stream_encoder_init_stream(
		enc, flac_write_cb, NULL, NULL, NULL, &fb);
	if (ist != FLAC__STREAM_ENCODER_INIT_STATUS_OK) {
		if (owned) FLAC__stream_encoder_delete(enc);
		return 0;
	}

	FLAC__bool ok = FLAC__stream_encoder_process_interleaved(enc, pcm_scratch, total_samples);
	ok = ok && FLAC__stream_encoder_finish(enc);
	if (owned) FLAC__stream_encoder_delete(enc);
	if (!ok || fb.overflow || fb.len == 0) return 0;

	// Append raw-deflate compressed subcode stream (matches libchdr_codec_cdfl.c)
	if (sub_is_all_zero) {
		if (fb.len + zero_sub_deflate_len > dst_cap) return 0;
		memcpy(dst + fb.len, zero_sub_deflate, zero_sub_deflate_len);
		return fb.len + zero_sub_deflate_len;
	}

	size_t sub_out_len = tdefl_compress_mem_to_mem(
		dst + fb.len, dst_cap - fb.len,
		sub_scratch, frames * CD_MAX_SUBCODE_DATA,
		TDEFL_DEFAULT_MAX_PROBES);
	if (sub_out_len == 0) return 0;
	return fb.len + sub_out_len;
}

// ============================================================================
// Fast SWAR CD-ROM ECC Verifier (4-wide P-parity + 4-wide Q-parity)
// Bit-for-bit identical to libchdr ecc_verify(), ~4x faster on ARMv7!
// ============================================================================

static const uint8_t s_ecchigh[256] = {
	0x00,0xf4,0xf5,0x01,0xf7,0x03,0x02,0xf6,0xf3,0x07,0x06,0xf2,0x04,0xf0,0xf1,0x05,
	0xfb,0x0f,0x0e,0xfa,0x0c,0xf8,0xf9,0x0d,0x08,0xfc,0xfd,0x09,0xff,0x0b,0x0a,0xfe,
	0xeb,0x1f,0x1e,0xea,0x1c,0xe8,0xe9,0x1d,0x18,0xec,0xed,0x19,0xef,0x1b,0x1a,0xee,
	0x10,0xe4,0xe5,0x11,0xe7,0x13,0x12,0xe6,0xe3,0x17,0x16,0xe2,0x14,0xe0,0xe1,0x15,
	0xcb,0x3f,0x3e,0xca,0x3c,0xc8,0xc9,0x3d,0x38,0xcc,0xcd,0x39,0xcf,0x3b,0x3a,0xce,
	0x30,0xc4,0xc5,0x31,0xc7,0x33,0x32,0xc6,0xc3,0x37,0x36,0xc2,0x34,0xc0,0xc1,0x35,
	0x20,0xd4,0xd5,0x21,0xd7,0x23,0x22,0xd6,0xd3,0x27,0x26,0xd2,0x24,0xd0,0xd1,0x25,
	0xdb,0x2f,0x2e,0xda,0x2c,0xd8,0xd9,0x2d,0x28,0xdc,0xdd,0x29,0xdf,0x2b,0x2a,0xde,
	0x8b,0x7f,0x7e,0x8a,0x7c,0x88,0x89,0x7d,0x78,0x8c,0x8d,0x79,0x8f,0x7b,0x7a,0x8e,
	0x70,0x84,0x85,0x71,0x87,0x73,0x72,0x86,0x83,0x77,0x76,0x82,0x74,0x80,0x81,0x75,
	0x60,0x94,0x95,0x61,0x97,0x63,0x62,0x96,0x93,0x67,0x66,0x92,0x64,0x90,0x91,0x65,
	0x9b,0x6f,0x6e,0x9a,0x6c,0x98,0x99,0x6d,0x68,0x9c,0x9d,0x69,0x9f,0x6b,0x6a,0x9e,
	0x40,0xb4,0xb5,0x41,0xb7,0x43,0x42,0xb6,0xb3,0x47,0x46,0xb2,0x44,0xb0,0xb1,0x45,
	0xbb,0x4f,0x4e,0xba,0x4c,0xb8,0xb9,0x4d,0x48,0xbc,0xbd,0x49,0xbf,0x4b,0x4a,0xbe,
	0xab,0x5f,0x5e,0xaa,0x5c,0xa8,0xa9,0x5d,0x58,0xac,0xad,0x59,0xaf,0x5b,0x5a,0xae,
	0x50,0xa4,0xa5,0x51,0xa7,0x53,0x52,0xa6,0xa3,0x57,0x56,0xa2,0x54,0xa0,0xa1,0x55
};

static inline uint16_t read_le16(const uint8_t *p) {
	uint16_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint32_t read_le32(const uint8_t *p) {
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint8_t fast_ecc_xtime(uint8_t x) {
	return (uint8_t)((x << 1) ^ ((x >> 7) * 0x1DU));
}

static inline uint32_t fast_ecc_xtime4(uint32_t t) {
	return ((t << 1) & 0xFEFEFEFEU) ^ (((t >> 7) & 0x01010101U) * 0x1DU);
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
static inline uint8x16_t fast_ecc_xtime16(uint8x16_t t) {
	uint8x16_t hi = vreinterpretq_u8_s8(vshrq_n_s8(vreinterpretq_s8_u8(t), 7));
	return veorq_u8(vshlq_n_u8(t, 1), vandq_u8(hi, vdupq_n_u8(0x1D)));
}

static inline uint8x8_t fast_ecc_xtime8(uint8x8_t t) {
	uint8x8_t hi = vreinterpret_u8_s8(vshr_n_s8(vreinterpret_s8_u8(t), 7));
	return veor_u8(vshl_n_u8(t, 1), vand_u8(hi, vdup_n_u8(0x1D)));
}
#endif

static inline void byteswap_cdda_sector(uint8_t *dst, const uint8_t *src) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
	// 2352 = 147 * 16 exact: 8x faster NEON byte-swap!
	for (uint32_t b = 0; b < 2352; b += 16) {
		vst1q_u8(dst + b, vrev16q_u8(vld1q_u8(src + b)));
	}
#else
	for (uint32_t b = 0; b < 2352; b += 2) {
		dst[b]     = src[b + 1];
		dst[b + 1] = src[b];
	}
#endif
}

static int ecc_verify_fast(const uint8_t *sector) {
	const uint8_t *data  = sector + 12;
	const int      mode2 = (sector[15] == 2);

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
	static const uint8_t mask_lo4_arr[16] = {
		0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
		0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
	};

	// 1. NEON P-parity: 16 rows/iteration for rows 0..79 (5 groups!)
	for (int row = 0; row < 80; row += 16) {
		uint8x16_t v1 = vdupq_n_u8(0);
		uint8x16_t v2 = vdupq_n_u8(0);
		const uint8_t *q = data + row;
		if (mode2 && row == 0) {
			uint8x16_t x = vandq_u8(vld1q_u8(q), vld1q_u8(mask_lo4_arr));
			v1 = fast_ecc_xtime16(x);
			v2 = x;
			q += 86;
			for (int comp = 1; comp < 24; comp++, q += 86) {
				x  = vld1q_u8(q);
				v1 = fast_ecc_xtime16(veorq_u8(v1, x));
				v2 = veorq_u8(v2, x);
			}
		} else {
			for (int comp = 0; comp < 24; comp++, q += 86) {
				uint8x16_t x = vld1q_u8(q);
				v1 = fast_ecc_xtime16(veorq_u8(v1, x));
				v2 = veorq_u8(v2, x);
			}
		}
		uint8_t idx[16], v2a[16];
		vst1q_u8(idx, veorq_u8(fast_ecc_xtime16(v1), v2));
		vst1q_u8(v2a, v2);
		const uint8_t *p0_exp = sector + 2076 + row;
		const uint8_t *p1_exp = sector + 2076 + 86 + row;
		for (int k = 0; k < 16; k++) {
			uint8_t p0 = s_ecchigh[idx[k]];
			if (p0_exp[k] != p0 || p1_exp[k] != (uint8_t)(v2a[k] ^ p0)) return 0;
		}
	}
	// Tail P rows 80..83 (4-wide SWAR)
	{
		uint32_t v1 = 0, v2 = 0;
		const uint8_t *q = data + 80;
		for (int comp = 0; comp < 24; comp++, q += 86) {
			uint32_t x = read_le32(q);
			v1 = fast_ecc_xtime4(v1 ^ x);
			v2 ^= x;
		}
		uint32_t p0 = ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)v1)         ^ (uint8_t)v2])
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >>  8)) ^ (uint8_t)(v2 >>  8)] <<  8)
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >> 16)) ^ (uint8_t)(v2 >> 16)] << 16)
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >> 24)) ^ (uint8_t)(v2 >> 24)] << 24);
		uint32_t p1 = v2 ^ p0;
		if (read_le32(sector + 2076 + 80) != p0 ||
		    read_le32(sector + 2076 + 86 + 80) != p1) {
			return 0;
		}
	}
#else
	// 1. SWAR P-parity (86 x 2 bytes at offset 2076): 4 rows/word
	for (int row = 0; row <= 80; row += 4) {
		uint32_t v1 = 0, v2 = 0;
		const uint8_t *q = data + row;
		if (mode2 && row == 0) {
			// comp 0 has x = 0 (first 4 header bytes masked in Mode 2)
			q += 86;
			for (int comp = 1; comp < 24; comp++, q += 86) {
				uint32_t x = read_le32(q);
				v1 = fast_ecc_xtime4(v1 ^ x);
				v2 ^= x;
			}
		} else {
			for (int comp = 0; comp < 24; comp++, q += 86) {
				uint32_t x = read_le32(q);
				v1 = fast_ecc_xtime4(v1 ^ x);
				v2 ^= x;
			}
		}
		uint32_t p0 = ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)v1)         ^ (uint8_t)v2])
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >>  8)) ^ (uint8_t)(v2 >>  8)] <<  8)
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >> 16)) ^ (uint8_t)(v2 >> 16)] << 16)
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >> 24)) ^ (uint8_t)(v2 >> 24)] << 24);
		uint32_t p1 = v2 ^ p0;
		if (read_le32(sector + 2076 + row) != p0 ||
		    read_le32(sector + 2076 + 86 + row) != p1) {
			return 0;
		}
	}
#endif
	// Tail P rows 84..85 (2 rows packed in low 16 bits)
	{
		uint32_t v1 = 0, v2 = 0;
		const uint8_t *q = data + 84;
		for (int comp = 0; comp < 24; comp++, q += 86) {
			uint32_t x = (uint32_t)read_le16(q);
			v1 = fast_ecc_xtime4(v1 ^ x);
			v2 ^= x;
		}
		uint16_t p0 = (uint16_t)(((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)v1)        ^ (uint8_t)v2])
		                       | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >> 8)) ^ (uint8_t)(v2 >> 8)] << 8));
		uint16_t p1 = (uint16_t)((v2 & 0xFFFFU) ^ p0);
		if (read_le16(sector + 2076 + 84) != p0 ||
		    read_le16(sector + 2076 + 86 + 84) != p1) {
			return 0;
		}
	}

	// 2. Verify Q-parity (52 x 2 bytes at offset 2248)
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
	// NEON Q-parity: 4 adjacent pairs (8 rows)/iteration for pairs 0..23
	for (int p = 0; p < 24; p += 4) {
		uint8x8_t v1 = vdup_n_u8(0);
		uint8x8_t v2 = vdup_n_u8(0);
		int off0 = 86 * p;
		int off1 = 86 * (p + 1);
		int off2 = 86 * (p + 2);
		int off3 = 86 * (p + 3);
		if (mode2) {
			for (int comp = 0; comp < 43; comp++) {
				uint16x4_t x16 = vdup_n_u16(0);
				if (off0 >= 4) x16 = vset_lane_u16(read_le16(data + off0), x16, 0);
				if (off1 >= 4) x16 = vset_lane_u16(read_le16(data + off1), x16, 1);
				if (off2 >= 4) x16 = vset_lane_u16(read_le16(data + off2), x16, 2);
				if (off3 >= 4) x16 = vset_lane_u16(read_le16(data + off3), x16, 3);
				uint8x8_t x = vreinterpret_u8_u16(x16);
				v1 = fast_ecc_xtime8(veor_u8(v1, x));
				v2 = veor_u8(v2, x);
				off0 += 88; if (off0 >= 2236) off0 -= 2236;
				off1 += 88; if (off1 >= 2236) off1 -= 2236;
				off2 += 88; if (off2 >= 2236) off2 -= 2236;
				off3 += 88; if (off3 >= 2236) off3 -= 2236;
			}
		} else {
			for (int comp = 0; comp < 43; comp++) {
				uint16x4_t x16 = vdup_n_u16(0);
				x16 = vset_lane_u16(read_le16(data + off0), x16, 0);
				x16 = vset_lane_u16(read_le16(data + off1), x16, 1);
				x16 = vset_lane_u16(read_le16(data + off2), x16, 2);
				x16 = vset_lane_u16(read_le16(data + off3), x16, 3);
				uint8x8_t x = vreinterpret_u8_u16(x16);
				v1 = fast_ecc_xtime8(veor_u8(v1, x));
				v2 = veor_u8(v2, x);
				off0 += 88; if (off0 >= 2236) off0 -= 2236;
				off1 += 88; if (off1 >= 2236) off1 -= 2236;
				off2 += 88; if (off2 >= 2236) off2 -= 2236;
				off3 += 88; if (off3 >= 2236) off3 -= 2236;
			}
		}
		uint8_t idx[8], v2a[8];
		vst1_u8(idx, veor_u8(fast_ecc_xtime8(v1), v2));
		vst1_u8(v2a, v2);
		const uint8_t *q0_exp = sector + 2248 + p * 2;
		const uint8_t *q1_exp = sector + 2248 + 52 + p * 2;
		for (int k = 0; k < 8; k++) {
			uint8_t q0 = s_ecchigh[idx[k]];
			if (q0_exp[k] != q0 || q1_exp[k] != (uint8_t)(v2a[k] ^ q0)) return 0;
		}
	}
	const int q_tail_start = 24;
#else
	const int q_tail_start = 0;
#endif
	// SWAR Q-parity: 2 adjacent pairs (4 rows)/word
	for (int p = q_tail_start; p < 26; p += 2) {
		uint32_t v1 = 0, v2 = 0;
		int off0 = 86 * p;
		int off1 = 86 * (p + 1);
		if (mode2) {
			for (int comp = 0; comp < 43; comp++) {
				uint32_t x0 = (off0 < 4) ? 0U : (uint32_t)read_le16(data + off0);
				uint32_t x1 = (off1 < 4) ? 0U : (uint32_t)read_le16(data + off1);
				uint32_t x  = x0 | (x1 << 16);
				v1 = fast_ecc_xtime4(v1 ^ x);
				v2 ^= x;
				off0 += 88; if (off0 >= 2236) off0 -= 2236;
				off1 += 88; if (off1 >= 2236) off1 -= 2236;
			}
		} else {
			for (int comp = 0; comp < 43; comp++) {
				uint32_t x = (uint32_t)read_le16(data + off0) |
				             ((uint32_t)read_le16(data + off1) << 16);
				v1 = fast_ecc_xtime4(v1 ^ x);
				v2 ^= x;
				off0 += 88; if (off0 >= 2236) off0 -= 2236;
				off1 += 88; if (off1 >= 2236) off1 -= 2236;
			}
		}
		uint32_t q0 = ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)v1)         ^ (uint8_t)v2])
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >>  8)) ^ (uint8_t)(v2 >>  8)] <<  8)
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >> 16)) ^ (uint8_t)(v2 >> 16)] << 16)
		            | ((uint32_t)s_ecchigh[fast_ecc_xtime((uint8_t)(v1 >> 24)) ^ (uint8_t)(v2 >> 24)] << 24);
		uint32_t q1 = v2 ^ q0;
		if (read_le32(sector + 2248 + p * 2) != q0 ||
		    read_le32(sector + 2248 + 52 + p * 2) != q1) {
			return 0;
		}
	}
	return 1;
}

// ============================================================================
// Fast Native 32-bit 128-bit Dedup Hash (single-cycle mul on ARMv7 Cortex-A9!)
// ============================================================================

static inline uint32_t rotl32(uint32_t x, int r) {
	return (x << r) | (x >> (32 - r));
}

static void dedup_hash128_fast(const uint8_t *p, size_t len, uint32_t salt,
                               uint64_t *h0_out, uint64_t *h1_out) {
	static const uint32_t P1 = 2654435761U;
	static const uint32_t P2 = 2246822519U;
	static const uint32_t P3 = 3266489917U;
	static const uint32_t P4 =  668265263U;
	static const uint32_t P5 =  374761393U;

	uint32_t v1 = P1 + P2 + salt;
	uint32_t v2 = P2 + (salt * P3);
	uint32_t v3 = salt ^ P4;
	uint32_t v4 = (0U - P1) + salt;

	const uint8_t *end = p + len;
	while (p + 16 <= end) {
		v1 = rotl32(v1 + read_le32(p +  0) * P2, 13) * P1;
		v2 = rotl32(v2 + read_le32(p +  4) * P2, 13) * P1;
		v3 = rotl32(v3 + read_le32(p +  8) * P2, 13) * P1;
		v4 = rotl32(v4 + read_le32(p + 12) * P2, 13) * P1;
		p += 16;
	}
	while (p + 4 <= end) {
		uint32_t w = read_le32(p) * P3;
		v1 = rotl32(v1 ^ w, 17) * P4;
		v2 = rotl32(v2 + w, 11) * P1;
		p += 4;
	}
	while (p < end) {
		uint32_t b = (uint32_t)(*p++) * P5;
		v3 = rotl32(v3 ^ b, 11) * P1;
		v4 = rotl32(v4 + b, 7)  * P2;
	}

	uint32_t a = rotl32(v1, 1)  + rotl32(v2, 7)  + rotl32(v3, 12) + rotl32(v4, 18) + (uint32_t)len;
	uint32_t b = (rotl32(v2, 5) + rotl32(v3, 11) + rotl32(v4, 17) + rotl32(v1, 23)) ^ (uint32_t)len;
	uint32_t c = (v1 ^ rotl32(v3, 15)) * P2 + P4;
	uint32_t d = (v2 ^ rotl32(v4, 19)) * P3 + P5;

	a ^= a >> 15; a *= P2; a ^= a >> 13; a *= P3; a ^= a >> 16;
	b ^= b >> 15; b *= P3; b ^= b >> 13; b *= P2; b ^= b >> 16;
	c ^= c >> 15; c *= P1; c ^= c >> 13; c *= P4; c ^= c >> 16;
	d ^= d >> 15; d *= P4; d ^= d >> 13; d *= P1; d ^= d >> 16;

	*h0_out = ((uint64_t)a << 32) | (uint64_t)b;
	*h1_out = ((uint64_t)c << 32) | (uint64_t)d;
}

typedef struct {
	uint64_t h0;
	uint64_t h1;
	uint32_t hunk_index;
	uint8_t  used;
} dedup_slot_t;

typedef struct {
	dedup_slot_t *slots;
	size_t        mask;
} dedup_table_t;

static uint32_t random_u32(void) {
	uint32_t v = 0;
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t r = read(fd, &v, sizeof(v));
		close(fd);
		if (r == (ssize_t)sizeof(v)) return v;
	}
	uint64_t t = telemetry_now_ns();
	return (uint32_t)(t ^ (t >> 32) ^ ((uint32_t)getpid() * 2654435761U));
}

static int dedup_init(dedup_table_t *dt, uint32_t total_hunks) {
	if (total_hunks == 0) return -1;
	// Guard against 32-bit size_t overflow in (total_hunks * 2) and doubling loop
	size_t max_hunks = (SIZE_MAX / 4U) / sizeof(dedup_slot_t);
	if ((size_t)total_hunks > max_hunks) return -1;
	size_t need = (size_t)total_hunks * 2U;
	size_t sz = 1024U;
	while (sz < need) {
		if (sz > SIZE_MAX / 2U) return -1;
		sz *= 2U;
	}
	dt->slots = (dedup_slot_t *)calloc(sz, sizeof(dedup_slot_t));
	if (!dt->slots) return -1;
	dt->mask = sz - 1;
	return 0;
}

static void dedup_free(dedup_table_t *dt) {
	free(dt->slots);
	dt->slots = NULL;
}

// Returns earlier hunk index if found, or UINT32_MAX if new (and inserts it).
static uint32_t dedup_lookup_or_insert(dedup_table_t *dt, uint64_t h0, uint64_t h1, uint32_t cur_hunk) {
	size_t idx = (size_t)h0 & dt->mask;
	for (size_t probes = 0; probes <= dt->mask; probes++) {
		if (!dt->slots[idx].used) {
			dt->slots[idx].used       = 1;
			dt->slots[idx].hunk_index = cur_hunk;
			dt->slots[idx].h0         = h0;
			dt->slots[idx].h1         = h1;
			return UINT32_MAX;
		}
		if (dt->slots[idx].h0 == h0 && dt->slots[idx].h1 == h1) {
			return dt->slots[idx].hunk_index;
		}
		idx = (idx + 1) & dt->mask;
	}
	return UINT32_MAX;
}

// ============================================================================
// 8 MiB Double-Buffered Asynchronous Raw-FD BIN / Optical CD Reader
// ============================================================================

#define BIN_READ_BUF_SIZE      (8U * 1024U * 1024U)
#define BIN_READ_BUF_FALLBACK  (2U * 1024U * 1024U)
#define BIN_FADVISE_STEP       (32ULL * 1024ULL * 1024ULL)
#define CD_PREFETCH_SECTORS    260U // ~611 KiB (10 x 26) per optical async prefetch chunk
#define CD_BURST_SECTORS       26U  // 61.1 KiB per SCSI SG_IO READ CD burst (fits <64 KiB USB limit)

typedef struct {
	int             fds[CUE_MAX_FILES];
	uint64_t        fadvise_off[CUE_MAX_FILES];
	int             num_files;
	cd_drive_t     *cd_drv;     // non-NULL when streaming directly from SuperDock optical drive
	char            cd_err[256];

	uint8_t        *buf[2];
	int             buf_file[2];
	uint64_t        buf_off[2];
	size_t          buf_len[2];
	size_t          chunk_size; // BIN_READ_BUF_SIZE for files, CD_PREFETCH_SECTORS*2352 for optical
	int             cur_idx;

	// Background prefetch request (operates on buf[cur_idx ^ 1])
	int             req_active;
	int             req_slot;
	int             req_file;
	uint64_t        req_off;
	int             stop;
	int             io_err;
	uint64_t        bg_read_ns;

	pthread_mutex_t mu;
	pthread_cond_t  cv_work;
	pthread_cond_t  cv_done;
	pthread_t       tid;
	int             started;
} bin_reader_t;

static int cd_lba_near_boundary(const cd_drive_t *drv, uint32_t lba, uint32_t count) {
	uint32_t end_lba = lba + count;
	if (end_lba + 152U >= drv->leadout_lba) return 1;
	for (int i = 0; i < drv->num_tracks; i++) {
		uint32_t tstart = drv->track_start_lba[i];
		uint32_t tend   = tstart + drv->track_frames[i];
		// Allow blanking unreadable run-out/postgap sectors within 152 frames of track boundaries
		if (lba < tstart + 4U && end_lba > tstart) return 1;
		if (end_lba + 152U >= tend && lba < tend + 4U) return 1;
	}
	return 0;
}

static void *br_thread_main(void *arg) {
	bin_reader_t *r = (bin_reader_t *)arg;
	pthread_mutex_lock(&r->mu);
	for (;;) {
		while (!r->req_active && !r->stop) {
			pthread_cond_wait(&r->cv_work, &r->mu);
		}
		if (!r->req_active && r->stop) break;

		int         slot  = r->req_slot;
		int         fidx  = r->req_file;
		uint64_t    off   = r->req_off;
		uint8_t    *dst   = r->buf[slot];
		int         fd    = r->fds[fidx];
		cd_drive_t *cd    = r->cd_drv;
		size_t      csz   = r->chunk_size;
		pthread_mutex_unlock(&r->mu);

		uint64_t t0 = telemetry_now_ns();
		size_t got = 0;
		int err = 0;
		char local_err[256] = {0};

		if (cd != NULL) {
			uint32_t start_lba = (uint32_t)(off / 2352ULL);
			uint32_t want_secs = (uint32_t)(csz / 2352U);
			if (start_lba < cd->leadout_lba) {
				if (start_lba + want_secs > cd->leadout_lba) {
					want_secs = cd->leadout_lba - start_lba;
				}
				uint32_t done_s = 0;
				while (done_s < want_secs) {
					uint32_t burst = want_secs - done_s;
					if (burst > CD_BURST_SECTORS) burst = CD_BURST_SECTORS;
					int near_bnd = cd_lba_near_boundary(cd, start_lba + done_s, burst);
					if (cd_drive_read_raw(cd, start_lba + done_s, burst,
					                      dst + (size_t)done_s * 2352U, near_bnd,
					                      local_err, sizeof(local_err)) != 0) {
						err = EIO;
						break;
					}
					done_s += burst;
				}
				got = (size_t)done_s * 2352U;
			}
		} else {
			while (got < csz) {
				ssize_t n = pread(fd, dst + got, csz - got, (off_t)(off + got));
				if (n < 0) {
					if (errno == EINTR) continue;
					err = errno;
					break;
				}
				if (n == 0) break; // EOF
				got += (size_t)n;
			}
		}
		uint64_t dt = telemetry_now_ns() - t0;

		pthread_mutex_lock(&r->mu);
		r->bg_read_ns    += dt;
		r->buf_file[slot] = fidx;
		r->buf_off[slot]  = off;
		r->buf_len[slot]  = err ? 0 : got;
		if (err && !r->io_err) {
			r->io_err = err;
			if (local_err[0]) snprintf(r->cd_err, sizeof(r->cd_err), "%s", local_err);
		}
		r->req_active = 0;
		pthread_cond_signal(&r->cv_done);
	}
	pthread_mutex_unlock(&r->mu);
	return NULL;
}

static void br_kick_prefetch_locked(bin_reader_t *r, int slot, int file_idx, uint64_t off) {
	r->req_slot   = slot;
	r->req_file   = file_idx;
	r->req_off    = off;
	r->req_active = 1;
	pthread_cond_signal(&r->cv_work);
}

static int bin_reader_init_ex(bin_reader_t *r, const cue_disc_t *disc, cd_drive_t *cd_drv,
                              char *errbuf, size_t errlen) {
	memset(r, 0, sizeof(*r));
	r->num_files   = disc->num_files;
	r->cd_drv      = cd_drv;
	r->chunk_size  = cd_drv ? ((size_t)CD_PREFETCH_SECTORS * 2352U) : BIN_READ_BUF_SIZE;
	r->cur_idx     = 0;
	r->buf_file[0] = -1;
	r->buf_file[1] = -1;
	for (int i = 0; i < CUE_MAX_FILES; i++) r->fds[i] = -1;

	size_t alloc_sz = cd_drv ? ((size_t)CD_PREFETCH_SECTORS * 2352U) : BIN_READ_BUF_SIZE;
	void *m0 = NULL, *m1 = NULL;
	if (posix_memalign(&m0, 4096, alloc_sz) != 0 ||
	    posix_memalign(&m1, 4096, alloc_sz) != 0 || !m0 || !m1) {
		free(m0); free(m1); m0 = m1 = NULL;
		alloc_sz = cd_drv ? ((size_t)CD_PREFETCH_SECTORS * 2352U) : BIN_READ_BUF_FALLBACK;
		if (posix_memalign(&m0, 4096, alloc_sz) != 0 ||
		    posix_memalign(&m1, 4096, alloc_sz) != 0 || !m0 || !m1) {
			free(m0);
			free(m1);
			snprintf(errbuf, errlen, "Out of memory allocating async read buffers");
			return -1;
		}
	}
	r->chunk_size = alloc_sz;
	r->buf[0] = (uint8_t *)m0;
	r->buf[1] = (uint8_t *)m1;

	if (!cd_drv) {
		for (int i = 0; i < disc->num_files; i++) {
			int fd = open(disc->files[i].path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
			struct stat fst;
			if (fd < 0 || fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
				int saved_err = (fd < 0) ? errno : EINVAL;
				if (fd >= 0) close(fd);
				snprintf(errbuf, errlen, "Cannot open regular BIN '%s': %s",
				         disc->files[i].path, strerror(saved_err));
				for (int j = 0; j < i; j++) {
					close(r->fds[j]);
					r->fds[j] = -1;
				}
				free(r->buf[0]);
				free(r->buf[1]);
				r->buf[0] = r->buf[1] = NULL;
				return -1;
			}
			posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
			r->fds[i] = fd;
		}
	}

	pthread_mutex_init(&r->mu, NULL);
	pthread_cond_init(&r->cv_work, NULL);
	pthread_cond_init(&r->cv_done, NULL);

	if (pthread_create(&r->tid, NULL, br_thread_main, r) != 0) {
		snprintf(errbuf, errlen, "Failed to start background reader thread");
		pthread_cond_destroy(&r->cv_done);
		pthread_cond_destroy(&r->cv_work);
		pthread_mutex_destroy(&r->mu);
		for (int i = 0; i < disc->num_files; i++) {
			if (r->fds[i] >= 0) { close(r->fds[i]); r->fds[i] = -1; }
		}
		free(r->buf[0]);
		free(r->buf[1]);
		r->buf[0] = r->buf[1] = NULL;
		return -1;
	}
	r->started = 1;

	// Kick immediate prefetch of start offset into slot 1 while setup finishes!
	if (disc->num_files > 0) {
		uint64_t init_off = (disc->num_tracks > 0) ? disc->tracks[0].file_offset_bytes : 0ULL;
		pthread_mutex_lock(&r->mu);
		br_kick_prefetch_locked(r, 1, 0, init_off);
		pthread_mutex_unlock(&r->mu);
	}
	return 0;
}

static uint64_t bin_reader_close(bin_reader_t *r) {
	uint64_t bg_ns = 0;
	if (r->started) {
		pthread_mutex_lock(&r->mu);
		r->stop = 1;
		pthread_cond_signal(&r->cv_work);
		pthread_mutex_unlock(&r->mu);
		pthread_join(r->tid, NULL);
		r->started = 0;
		bg_ns = r->bg_read_ns;
		pthread_cond_destroy(&r->cv_done);
		pthread_cond_destroy(&r->cv_work);
		pthread_mutex_destroy(&r->mu);
	}
	for (int i = 0; i < r->num_files; i++) {
		if (r->fds[i] >= 0) {
			posix_fadvise(r->fds[i], 0, 0, POSIX_FADV_DONTNEED);
			close(r->fds[i]);
			r->fds[i] = -1;
		}
	}
	free(r->buf[0]);
	free(r->buf[1]);
	r->buf[0] = r->buf[1] = NULL;
	return bg_ns;
}

static int bin_reader_read(bin_reader_t *r, int file_idx, uint64_t want_off,
                           uint8_t *dst, size_t nbytes, uint64_t *read_ns_out) {
	int cur = r->cur_idx;

	// Fast path: already in active 2 MiB buffer (0 locks, 0 syscalls!)
	if (r->buf_file[cur] == file_idx &&
	    nbytes <= r->buf_len[cur] &&
	    want_off >= r->buf_off[cur] &&
	    (want_off - r->buf_off[cur]) <= (r->buf_len[cur] - nbytes)) {
		memcpy(dst, r->buf[cur] + (size_t)(want_off - r->buf_off[cur]), nbytes);
		return 0;
	}

	uint64_t t0 = telemetry_now_ns();
	pthread_mutex_lock(&r->mu);
	while (r->req_active) {
		pthread_cond_wait(&r->cv_done, &r->mu);
	}

	int pre = cur ^ 1;

	// Case 1: Boundary straddle between end of cur and start of pre (e.g., 2352B sector crossing 2 MiB!)
	if (r->buf_file[cur] == file_idx &&
	    r->buf_file[pre] == file_idx &&
	    want_off >= r->buf_off[cur] &&
	    want_off < r->buf_off[cur] + r->buf_len[cur] &&
	    r->buf_off[pre] == r->buf_off[cur] + r->buf_len[cur]) {
		size_t first_part = (size_t)(r->buf_off[cur] + r->buf_len[cur] - want_off);
		size_t second_part = nbytes - first_part;
		if (r->buf_len[pre] >= second_part) {
			memcpy(dst, r->buf[cur] + (size_t)(want_off - r->buf_off[cur]), first_part);
			memcpy(dst + first_part, r->buf[pre], second_part);
			// Swap cur <-> pre and kick prefetch of next chunk into old cur!
			r->cur_idx = pre;
			uint64_t next_off = r->buf_off[pre] + r->buf_len[pre];
			if (r->buf_len[pre] == r->chunk_size) {
				br_kick_prefetch_locked(r, cur, file_idx, next_off);
			}
			pthread_mutex_unlock(&r->mu);
			*read_ns_out += (telemetry_now_ns() - t0);
			// Evict older pages periodically (regular files only)
			if (!r->cd_drv && want_off > r->fadvise_off[file_idx] + BIN_FADVISE_STEP) {
				posix_fadvise(r->fds[file_idx], (off_t)r->fadvise_off[file_idx],
				              (off_t)(want_off - r->fadvise_off[file_idx]), POSIX_FADV_DONTNEED);
				r->fadvise_off[file_idx] = want_off;
			}
			return 0;
		}
	}

	// Case 2: Prefetch buffer `pre` already covers [want_off, want_off + nbytes)
	if (r->buf_file[pre] == file_idx &&
	    nbytes <= r->buf_len[pre] &&
	    want_off >= r->buf_off[pre] &&
	    (want_off - r->buf_off[pre]) <= (r->buf_len[pre] - nbytes)) {
		r->cur_idx = pre;
		uint64_t next_off = r->buf_off[pre] + r->buf_len[pre];
		if (r->buf_len[pre] == r->chunk_size) {
			br_kick_prefetch_locked(r, cur, file_idx, next_off);
		}
		pthread_mutex_unlock(&r->mu);
		*read_ns_out += (telemetry_now_ns() - t0);
		memcpy(dst, r->buf[pre] + (size_t)(want_off - r->buf_off[pre]), nbytes);
		if (!r->cd_drv && want_off > r->fadvise_off[file_idx] + BIN_FADVISE_STEP) {
			posix_fadvise(r->fds[file_idx], (off_t)r->fadvise_off[file_idx],
			              (off_t)(want_off - r->fadvise_off[file_idx]), POSIX_FADV_DONTNEED);
			r->fadvise_off[file_idx] = want_off;
		}
		return 0;
	}

	// Case 3: Cache miss (new .bin file or seek) -> fetch want_off into cur, then kick pre!
	br_kick_prefetch_locked(r, cur, file_idx, want_off);
	while (r->req_active) {
		pthread_cond_wait(&r->cv_done, &r->mu);
	}
	size_t got = r->buf_len[cur];
	if (got == r->chunk_size) {
		br_kick_prefetch_locked(r, pre, file_idx, want_off + got);
	}
	pthread_mutex_unlock(&r->mu);
	*read_ns_out += (telemetry_now_ns() - t0);

	if (got < nbytes) return -1;
	memcpy(dst, r->buf[cur], nbytes);
	return 0;
}

// ============================================================================
// 16 MiB Double-Buffered Asynchronous Raw-FD Writer (bypasses glibc 4K stdio!)
// Crucial on MiSTer where /media/fat & /media/usb0 are mounted exfat rw,sync:
// 16 MiB write bursts cut synchronous FAT flush overhead 4x vs 4 MiB chunks!
// ============================================================================

#define AW_BUF_SIZE     (16U * 1024U * 1024U)
#define AW_BUF_FALLBACK (4U * 1024U * 1024U)

typedef struct {
	int             fd;
	uint8_t        *buf[2];
	size_t          buf_cap;
	size_t          len[2];
	int             active_idx;
	int             pending_idx;
	int             stop;
	int             io_err;
	uint64_t        bg_write_ns;
	pthread_mutex_t mu;
	pthread_cond_t  cv_work;
	pthread_cond_t  cv_done;
	pthread_t       tid;
	int             started;
} async_writer_t;

static void *aw_thread_main(void *arg) {
	async_writer_t *aw = (async_writer_t *)arg;
	pthread_mutex_lock(&aw->mu);
	for (;;) {
		while (aw->pending_idx < 0 && !aw->stop) {
			pthread_cond_wait(&aw->cv_work, &aw->mu);
		}
		if (aw->pending_idx < 0 && aw->stop) break;

		int      idx = aw->pending_idx;
		uint8_t *ptr = aw->buf[idx];
		size_t   n   = aw->len[idx];
		int      had_err = aw->io_err;
		pthread_mutex_unlock(&aw->mu);

		int err = 0;
		uint64_t dt = 0;
		if (!had_err && n > 0) {
			uint64_t t0 = telemetry_now_ns();
			size_t off = 0;
			while (off < n) {
				ssize_t w = write(aw->fd, ptr + off, n - off);
				if (w < 0) {
					if (errno == EINTR) continue;
					err = errno;
					break;
				}
				if (w == 0) {
					err = ENOSPC;
					break;
				}
				off += (size_t)w;
			}
			dt = telemetry_now_ns() - t0;
		}

		pthread_mutex_lock(&aw->mu);
		aw->bg_write_ns += dt;
		if (err && !aw->io_err) aw->io_err = err;
		aw->len[idx]    = 0;
		aw->pending_idx = -1;
		pthread_cond_signal(&aw->cv_done);
	}
	pthread_mutex_unlock(&aw->mu);
	return NULL;
}

static int aw_open_unique(async_writer_t *aw, const char *dir, const char *disc_name,
                          char *tmp_path_out, size_t tmp_path_sz,
                          char *errbuf, size_t errlen) {
	memset(aw, 0, sizeof(*aw));
	aw->fd          = -1;
	aw->active_idx  = 0;
	aw->pending_idx = -1;

	size_t cap = AW_BUF_SIZE;
	void *m0 = NULL, *m1 = NULL;
	if (posix_memalign(&m0, 4096, cap) != 0 ||
	    posix_memalign(&m1, 4096, cap) != 0 || !m0 || !m1) {
		free(m0); free(m1); m0 = m1 = NULL;
		cap = AW_BUF_FALLBACK;
		if (posix_memalign(&m0, 4096, cap) != 0 ||
		    posix_memalign(&m1, 4096, cap) != 0 || !m0 || !m1) {
			free(m0);
			free(m1);
			snprintf(errbuf, errlen, "Out of memory allocating async write buffers");
			return -1;
		}
	}
	aw->buf_cap = cap;
	aw->buf[0]  = (uint8_t *)m0;
	aw->buf[1]  = (uint8_t *)m1;

	// Create unique temp file with O_EXCL | O_NOFOLLOW to prevent symlink overwrite & races
	int open_err = EEXIST;
	for (int attempt = 0; attempt < 32; attempt++) {
		uint32_t rnd = random_u32();
		int n = snprintf(tmp_path_out, tmp_path_sz, "%s/%s.chd.tmp.%08x",
		                 dir, disc_name, rnd);
		if (n < 0 || (size_t)n >= tmp_path_sz) {
			snprintf(errbuf, errlen, "Temporary CHD path exceeds maximum length");
			free(aw->buf[0]);
			free(aw->buf[1]);
			aw->buf[0] = aw->buf[1] = NULL;
			return -1;
		}
		aw->fd = open(tmp_path_out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
		if (aw->fd >= 0) break;
		open_err = errno;
		if (open_err != EEXIST) break;
	}
	if (aw->fd < 0) {
		snprintf(errbuf, errlen, "Cannot create temp CHD '%s': %s", tmp_path_out, strerror(open_err));
		free(aw->buf[0]);
		free(aw->buf[1]);
		aw->buf[0] = aw->buf[1] = NULL;
		return -1;
	}

	pthread_mutex_init(&aw->mu, NULL);
	pthread_cond_init(&aw->cv_work, NULL);
	pthread_cond_init(&aw->cv_done, NULL);

	if (pthread_create(&aw->tid, NULL, aw_thread_main, aw) != 0) {
		snprintf(errbuf, errlen, "Failed to start background writer thread");
		pthread_cond_destroy(&aw->cv_done);
		pthread_cond_destroy(&aw->cv_work);
		pthread_mutex_destroy(&aw->mu);
		close(aw->fd);
		aw->fd = -1;
		free(aw->buf[0]);
		free(aw->buf[1]);
		aw->buf[0] = aw->buf[1] = NULL;
		return -1;
	}
	aw->started = 1;
	return 0;
}

static int aw_submit_active(async_writer_t *aw, uint64_t *wait_ns_out) {
	if (aw->len[aw->active_idx] == 0) return 0;

	uint64_t t0 = telemetry_now_ns();
	pthread_mutex_lock(&aw->mu);
	while (aw->pending_idx >= 0) {
		pthread_cond_wait(&aw->cv_done, &aw->mu);
	}
	int err = aw->io_err;
	if (!err) {
		aw->pending_idx = aw->active_idx;
		aw->active_idx ^= 1;
		aw->len[aw->active_idx] = 0;
		pthread_cond_signal(&aw->cv_work);
	}
	pthread_mutex_unlock(&aw->mu);
	*wait_ns_out += (telemetry_now_ns() - t0);

	if (err) {
		errno = err;
		return -1;
	}
	return 0;
}

static int aw_append(async_writer_t *aw, const void *src, size_t n, uint64_t *wait_ns_out) {
	const uint8_t *p = (const uint8_t *)src;
	while (n > 0) {
		size_t cur   = aw->len[aw->active_idx];
		size_t avail = aw->buf_cap - cur;
		size_t take  = (n < avail) ? n : avail;
		memcpy(aw->buf[aw->active_idx] + cur, p, take);
		aw->len[aw->active_idx] = cur + take;
		p += take;
		n -= take;
		if (aw->len[aw->active_idx] == aw->buf_cap) {
			if (aw_submit_active(aw, wait_ns_out) != 0) return -1;
		}
	}
	return 0;
}

static int aw_finish(async_writer_t *aw, const uint8_t *header_buf, size_t header_len,
                     uint64_t *wait_ns_out, uint64_t *sync_ns_out, uint64_t *bg_ns_out) {
	if (aw_submit_active(aw, wait_ns_out) != 0) return -1;

	uint64_t d0 = telemetry_now_ns();
	pthread_mutex_lock(&aw->mu);
	while (aw->pending_idx >= 0) {
		pthread_cond_wait(&aw->cv_done, &aw->mu);
	}
	aw->stop = 1;
	pthread_cond_signal(&aw->cv_work);
	pthread_mutex_unlock(&aw->mu);

	pthread_join(aw->tid, NULL);
	aw->started = 0;
	*wait_ns_out += (telemetry_now_ns() - d0);

	if (aw->io_err) {
		errno = aw->io_err;
		return -1;
	}

	uint64_t s0 = telemetry_now_ns();
	size_t off = 0;
	while (off < header_len) {
		ssize_t w = pwrite(aw->fd, header_buf + off, header_len - off, (off_t)off);
		if (w < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		off += (size_t)w;
	}
	if (fsync(aw->fd) != 0) return -1;
	uint64_t sdt = telemetry_now_ns() - s0;

	*sync_ns_out += sdt;
	*wait_ns_out += sdt;
	*bg_ns_out    = aw->bg_write_ns + sdt;

	close(aw->fd);
	aw->fd = -1;
	pthread_cond_destroy(&aw->cv_done);
	pthread_cond_destroy(&aw->cv_work);
	pthread_mutex_destroy(&aw->mu);
	free(aw->buf[0]);
	free(aw->buf[1]);
	aw->buf[0] = aw->buf[1] = NULL;
	return 0;
}

static void aw_abort(async_writer_t *aw) {
	if (aw->started) {
		pthread_mutex_lock(&aw->mu);
		aw->stop = 1;
		pthread_cond_signal(&aw->cv_work);
		pthread_mutex_unlock(&aw->mu);
		pthread_join(aw->tid, NULL);
		aw->started = 0;
		pthread_cond_destroy(&aw->cv_done);
		pthread_cond_destroy(&aw->cv_work);
		pthread_mutex_destroy(&aw->mu);
	}
	if (aw->fd >= 0) {
		close(aw->fd);
		aw->fd = -1;
	}
	free(aw->buf[0]);
	free(aw->buf[1]);
	aw->buf[0] = aw->buf[1] = NULL;
}

// ============================================================================
// CHT2 Metadata + Overall SHA-1 (matches MAME chd_file::compute_overall_sha1)
// ============================================================================

typedef struct {
	uint8_t tag[4];
	uint8_t sha1[20];
} meta_hash_entry_t;

static int cmp_meta_hash(const void *a, const void *b) {
	return memcmp(a, b, sizeof(meta_hash_entry_t));
}

static int compute_overall_sha1(const uint8_t rawsha1[20],
                                const char (*meta_strings)[160],
                                const uint32_t *meta_lens,
                                int num_meta,
                                uint8_t overall_out[20]) {
	if (num_meta <= 0 || num_meta > CUE_MAX_TRACKS) return -1;
	meta_hash_entry_t *entries = (meta_hash_entry_t *)malloc((size_t)num_meta * sizeof(meta_hash_entry_t));
	if (!entries) return -1;
	for (int i = 0; i < num_meta; i++) {
		put_be32(entries[i].tag, CDROM_TRACK_METADATA2_TAG);
		sha1_oneshot((const uint8_t *)meta_strings[i], meta_lens[i], entries[i].sha1);
	}
	if (num_meta > 1) {
		qsort(entries, (size_t)num_meta, sizeof(meta_hash_entry_t), cmp_meta_hash);
	}

	sha1_ctx_t ctx;
	sha1_init(&ctx);
	sha1_update(&ctx, rawsha1, 20);
	for (int i = 0; i < num_meta; i++) {
		sha1_update(&ctx, entries[i].tag, 4);
		sha1_update(&ctx, entries[i].sha1, 20);
	}
	sha1_final(&ctx, overall_out);
	free(entries);
	return 0;
}

// ============================================================================
// Full libchdr Read-Back Verification (overlapped with FPGA HW SHA-1!)
// ============================================================================

static int sha1_is_all_zero(const uint8_t h[20]) {
	for (int i = 0; i < 20; i++) {
		if (h[i] != 0) return 0;
	}
	return 1;
}

#define VERIFY_MAX_HUNKBYTES (1024U * 1024U) // 1 MiB cap to prevent OOM DoS on crafted CHDs

static inline int check_cancelled(chd_cancel_cb cb, void *ud) {
	return (cb && cb(ud)) ? 1 : 0;
}

static int verify_chd_file(const char *chd_path,
                           const uint8_t expected_rawsha1[20],
                           const uint8_t expected_sha1[20],
                           accel_backend_t *accel,
                           chd_telemetry_t *telem,
                           chd_progress_cb progress_cb,
                           void *progress_userdata,
                           chd_cancel_cb cancel_cb,
                           void *cancel_userdata,
                           char *errbuf, size_t errlen) {
	uint64_t vt0 = telemetry_now_ns();
	chd_file *chd = NULL;
	chd_error err = chd_open(chd_path, CHD_OPEN_READ, NULL, &chd);
	if (err != CHDERR_NONE) {
		snprintf(errbuf, errlen, "Verify failed: chd_open returned %d (%s)", err, chd_error_string(err));
		return -1;
	}

	const chd_header *hdr = chd_get_header(chd);
	if (hdr->hunkcount == 0 || hdr->hunkbytes == 0 || hdr->logicalbytes == 0 ||
	    hdr->hunkbytes > VERIFY_MAX_HUNKBYTES) {
		snprintf(errbuf, errlen, "Verify failed: invalid CHD geometry (hunkbytes=%u)", hdr->hunkbytes);
		chd_close(chd);
		return -1;
	}
	uint64_t max_logical = (uint64_t)hdr->hunkcount * (uint64_t)hdr->hunkbytes;
	uint64_t min_logical = (uint64_t)(hdr->hunkcount - 1U) * (uint64_t)hdr->hunkbytes;
	if (hdr->logicalbytes > max_logical || hdr->logicalbytes <= min_logical) {
		snprintf(errbuf, errlen, "Verify failed: inconsistent CHD logicalbytes vs hunk geometry");
		chd_close(chd);
		return -1;
	}

	const uint8_t *target_rawsha1 = expected_rawsha1;
	if (expected_rawsha1 != NULL) {
		if (memcmp(hdr->rawsha1, expected_rawsha1, 20) != 0 ||
		    (expected_sha1 != NULL && memcmp(hdr->sha1, expected_sha1, 20) != 0)) {
			snprintf(errbuf, errlen, "Verify failed: header SHA-1 mismatch");
			chd_close(chd);
			return -1;
		}
	} else {
		// Self-verifying an existing CHD on disk: require v3+ and a non-zero header SHA-1
		if (hdr->version < 3) {
			snprintf(errbuf, errlen, "Verify failed: unsupported legacy CHD version %u", hdr->version);
			chd_close(chd);
			return -1;
		}
		target_rawsha1 = (hdr->version >= 4) ? hdr->rawsha1 : hdr->sha1;
		if (sha1_is_all_zero(target_rawsha1)) {
			snprintf(errbuf, errlen, "Verify failed: CHD header rawsha1 is empty/incomplete");
			chd_close(chd);
			return -1;
		}
		if (telem) {
			telem->raw_bytes_in = hdr->logicalbytes;
			telem->total_hunks  = hdr->hunkcount;
		}
	}

	// Double-buffered batch buffers (32-byte aligned for ARM burst DDR3 copy)
	const uint32_t batch_hunks = (hdr->hunkbytes <= 20480U) ? ACCEL_MAX_LANES : 1U;
	size_t vbuf_sz = (size_t)batch_hunks * hdr->hunkbytes;
	int use_hw_sha1 = 0;
	if (accel && accel->fpga_has_sha1 && vbuf_sz <= ACCEL_MAX_SHA_CHUNK) {
		int used = 0;
		if (accel_sha1_init(accel, &used) == 0 && used) {
			use_hw_sha1 = 1;
		}
	}

	void *m0 = NULL, *m1 = NULL;
	if (posix_memalign(&m0, 32, vbuf_sz) != 0 ||
	    posix_memalign(&m1, 32, vbuf_sz) != 0 || !m0 || !m1) {
		free(m0);
		free(m1);
		snprintf(errbuf, errlen, "Verify failed: out of memory");
		chd_close(chd);
		return -1;
	}
	uint8_t *vbuf[2] = { (uint8_t *)m0, (uint8_t *)m1 };

	sha1_ctx_t sha;
	if (!use_hw_sha1) sha1_init(&sha);

	uint64_t remaining = hdr->logicalbytes;
	uint64_t last_cb_ns = telemetry_now_ns();
	uint8_t  actual_rawsha1[20];
	int      cur = 0;
	int      hw_inflight = 0;

	for (uint32_t h = 0; h < hdr->hunkcount; ) {
		uint32_t B = hdr->hunkcount - h;
		if (B > batch_hunks) B = batch_hunks;

		// Decompress B hunks into vbuf[cur] WHILE FPGA hashes previous batch!
		size_t batch_bytes = 0;
		for (uint32_t bi = 0; bi < B; bi++) {
			err = chd_read(chd, h + bi, vbuf[cur] + batch_bytes);
			if (err != CHDERR_NONE) {
				if (hw_inflight) accel_sha1_update_collect(accel, 0, NULL);
				snprintf(errbuf, errlen, "Verify failed at hunk %u/%u: %s",
				         h + bi, hdr->hunkcount, chd_error_string(err));
				free(vbuf[0]);
				free(vbuf[1]);
				chd_close(chd);
				return -1;
			}
			uint64_t take = (remaining < hdr->hunkbytes) ? remaining : hdr->hunkbytes;
			batch_bytes += (size_t)take;
			remaining   -= take;
		}

		h += B;
		int is_last = (h == hdr->hunkcount);

		if (use_hw_sha1) {
			if (hw_inflight) {
				if (accel_sha1_update_collect(accel, 0, NULL) != 0) {
					snprintf(errbuf, errlen, "Verify failed: FPGA SHA-1 collect error");
					free(vbuf[0]);
					free(vbuf[1]);
					chd_close(chd);
					return -1;
				}
				hw_inflight = 0;
			}
			// Safe window (mailbox idle): check cancel & update live HDMI/CLI verify progress
			if (check_cancelled(cancel_cb, cancel_userdata)) {
				free(vbuf[0]);
				free(vbuf[1]);
				chd_close(chd);
				return 1;
			}
			{
				uint64_t now = telemetry_now_ns();
				if (progress_cb && (now - last_cb_ns > 200000000ULL)) {
					if (telem) telem->verify_ns = now - vt0;
					progress_cb("VERIFYING", h - B, hdr->hunkcount, telem, progress_userdata);
					last_cb_ns = now;
				}
			}
			if (accel_sha1_update_submit(accel, vbuf[cur], batch_bytes, 0) != 1) {
				snprintf(errbuf, errlen, "Verify failed: FPGA SHA-1 submit error");
				free(vbuf[0]);
				free(vbuf[1]);
				chd_close(chd);
				return -1;
			}
			hw_inflight = 1;
			cur ^= 1;
		} else {
			sha1_update(&sha, vbuf[cur], batch_bytes);
			if (check_cancelled(cancel_cb, cancel_userdata)) {
				free(vbuf[0]);
				free(vbuf[1]);
				chd_close(chd);
				return 1;
			}
			uint64_t now = telemetry_now_ns();
			if (progress_cb && (is_last || now - last_cb_ns > 150000000ULL)) {
				if (telem) telem->verify_ns = now - vt0;
				progress_cb("VERIFYING", h, hdr->hunkcount, telem, progress_userdata);
				last_cb_ns = now;
			}
		}
	}

	if (use_hw_sha1) {
		if (hw_inflight) {
			if (accel_sha1_update_collect(accel, 0, NULL) != 0) {
				snprintf(errbuf, errlen, "Verify failed: FPGA SHA-1 collect error");
				free(vbuf[0]);
				free(vbuf[1]);
				chd_close(chd);
				return -1;
			}
		}
		int used = 0;
		if (accel_sha1_final(accel, actual_rawsha1, &used) != 0) {
			snprintf(errbuf, errlen, "Verify failed: FPGA SHA-1 final error");
			free(vbuf[0]);
			free(vbuf[1]);
			chd_close(chd);
			return -1;
		}
		if (progress_cb) {
			if (telem) telem->verify_ns = telemetry_now_ns() - vt0;
			progress_cb("VERIFYING", hdr->hunkcount, hdr->hunkcount, telem, progress_userdata);
		}
	} else {
		sha1_final(&sha, actual_rawsha1);
	}

	free(vbuf[0]);
	free(vbuf[1]);
	chd_close(chd);

	if (telem) telem->verify_ns = telemetry_now_ns() - vt0;

	if (memcmp(actual_rawsha1, target_rawsha1, 20) != 0) {
		snprintf(errbuf, errlen, "Verify failed: decompressed rawsha1 mismatch!");
		return -1;
	}
	return 0;
}

// Compute expected CHD rawsha1 directly from source .bin/.iso files so
// --delete-existing only deletes originals when the existing .chd actually
// contains the exact same disc data.
static int compute_source_disc_rawsha1(const cue_disc_t *disc,
                                       uint8_t rawsha1_out[20],
                                       chd_cancel_cb cancel_cb,
                                       void *cancel_userdata,
                                       char *errbuf, size_t errlen) {
	bin_reader_t br;
	if (bin_reader_init_ex(&br, disc, NULL, errbuf, errlen) != 0) {
		return -1;
	}

	sha1_ctx_t sha;
	sha1_init(&sha);
	uint8_t sector_tmp[CD_MAX_SECTOR_DATA];
	uint8_t frame_buf[CD_FRAME_SIZE];
	uint64_t dummy_ns = 0;

	for (int t = 0; t < disc->num_tracks; t++) {
		const cue_track_t *tr = &disc->tracks[t];
		uint32_t tot = tr->frames + tr->pad_frames;
		for (uint32_t f = 0; f < tot; f++) {
			if ((f & 63U) == 0U && check_cancelled(cancel_cb, cancel_userdata)) {
				bin_reader_close(&br);
				return 1;
			}
			memset(frame_buf, 0, sizeof(frame_buf));
			if (f < tr->frames) {
				uint64_t want_off = tr->file_offset_bytes + (uint64_t)f * tr->sector_size;
				if (tr->type == TRACK_AUDIO) {
					if (bin_reader_read(&br, tr->file_index, want_off,
					                    sector_tmp, tr->sector_size, &dummy_ns) != 0) {
						snprintf(errbuf, errlen, "Source read failed on '%s' at offset %" PRIu64,
						         disc->files[tr->file_index].path, want_off);
						bin_reader_close(&br);
						return -1;
					}
					for (uint32_t b = 0; b < 2352U; b += 2U) {
						frame_buf[b]     = sector_tmp[b + 1];
						frame_buf[b + 1] = sector_tmp[b];
					}
				} else {
					if (bin_reader_read(&br, tr->file_index, want_off,
					                    frame_buf, tr->sector_size, &dummy_ns) != 0) {
						snprintf(errbuf, errlen, "Source read failed on '%s' at offset %" PRIu64,
						         disc->files[tr->file_index].path, want_off);
						bin_reader_close(&br);
						return -1;
					}
				}
			}
			sha1_update(&sha, frame_buf, CD_FRAME_SIZE);
		}
	}

	bin_reader_close(&br);
	sha1_final(&sha, rawsha1_out);
	return 0;
}

// ============================================================================
// Safe Deletion Helper (never deletes a .bin shared by another sibling .cue)
// ============================================================================

static int same_file_inode(const char *a, const char *b) {
	if (strcmp(a, b) == 0) return 1;
	struct stat sa, sb;
	if (stat(a, &sa) == 0 && stat(b, &sb) == 0) {
		return (sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino);
	}
	return 0;
}

static int bin_referenced_by_other_cue(const cue_disc_t *disc, const char *bin_path) {
	DIR *d = opendir(disc->base_dir);
	if (!d) return 1; // err on side of caution: do NOT delete if we cannot scan dir

	cue_disc_t *other = (cue_disc_t *)malloc(sizeof(*other));
	if (!other) {
		closedir(d);
		return 1; // err on side of caution on OOM
	}

	struct dirent *ent;
	char other_path[CUE_PATH_MAX];
	int shared = 0;

	while ((ent = readdir(d)) != NULL) {
		size_t nl = strlen(ent->d_name);
		if (nl < 5 || strcasecmp(ent->d_name + nl - 4, ".cue") != 0) continue;

		int pn = snprintf(other_path, sizeof(other_path), "%s/%s", disc->base_dir, ent->d_name);
		if (pn < 0 || (size_t)pn >= sizeof(other_path)) continue;
		if (same_file_inode(other_path, disc->cue_path)) continue;

		char dummy_err[128];
		if (cue_parse(other_path, other, dummy_err, sizeof(dummy_err)) == 0) {
			for (int i = 0; i < other->num_files; i++) {
				if (same_file_inode(other->files[i].path, bin_path)) {
					shared = 1;
					break;
				}
			}
		}
		if (shared) break;
	}

	free(other);
	closedir(d);
	return shared;
}

static void fsync_parent_dir(const char *dir_path) {
	int dfd = open(dir_path, O_RDONLY | O_DIRECTORY);
	if (dfd >= 0) {
		fsync(dfd);
		close(dfd);
	}
}

static void delete_disc_originals(const cue_disc_t *disc) {
	for (int i = 0; i < disc->num_files; i++) {
		if (!bin_referenced_by_other_cue(disc, disc->files[i].path)) {
			unlink(disc->files[i].path);
		}
	}
	if (!disc->is_iso) {
		unlink(disc->cue_path);
	}
	fsync_parent_dir(disc->base_dir);
}

// ============================================================================
// Main Conversion Pipeline: chd_convert_disc()
// ============================================================================

typedef struct {
	uint8_t  type;
	uint32_t length;
	uint64_t offset;
	uint16_t crc16;
} hunk_entry_t;

typedef struct {
	uint32_t h_base;
	uint32_t B;
	int      all_full_hunks;
	int      is_fused;       // 1 when running async v1.6 CMD_ZSTD_SHA_BATCH
	int      hunk_raw_valid; // 1 when hunk_raw (2448B stride) has been populated
	uint8_t  zstd_mask;      // 4-bit active Zstd lane mask for fused batch
	uint8_t *hunk_raw;       // 32B aligned, ACCEL_MAX_LANES * hunkbytes (lazy/fallback)
	uint8_t *base_buf;       // 32B aligned, ACCEL_MAX_LANES * base_hunk_bytes (raw 2352B sectors)
	uint8_t *zstd_in_buf;    // 32B aligned, ACCEL_MAX_LANES * base_hunk_bytes (ECC-scrubbed, non-fused only)
	uint8_t *comp_cdzs;      // 32B aligned, ACCEL_MAX_LANES * comp_cap (payload at +32)
	uint8_t *comp_cdfl;      // ACCEL_MAX_LANES * comp_cap

	int      all_audio[ACCEL_MAX_LANES];
	uint32_t valid_frames[ACCEL_MAX_LANES];
	uint64_t dh0[ACCEL_MAX_LANES];
	uint64_t dh1[ACCEL_MAX_LANES];
	uint8_t  ecc_mask[ACCEL_MAX_LANES];
	int      is_self[ACCEL_MAX_LANES];
	uint32_t self_ref[ACCEL_MAX_LANES];
	uint16_t crc16[ACCEL_MAX_LANES];
	uint8_t  best_type[ACCEL_MAX_LANES];
	size_t   best_len[ACCEL_MAX_LANES];
	const uint8_t *best_ptr[ACCEL_MAX_LANES];

	const uint8_t *raw_base_srcs[ACCEL_MAX_LANES];
	uint8_t       *z_dsts_by_slot[ACCEL_MAX_LANES];
	size_t         z_caps_by_slot[ACCEL_MAX_LANES];
	size_t         z_out_lens_by_slot[ACCEL_MAX_LANES];

	int            z_count;
	uint32_t       z_slot_to_bi[ACCEL_MAX_LANES];
	const uint8_t *z_srcs[ACCEL_MAX_LANES];
	size_t         z_lens[ACCEL_MAX_LANES];
	uint8_t       *z_dsts[ACCEL_MAX_LANES];
	size_t         z_caps[ACCEL_MAX_LANES];
	size_t         z_out_lens[ACCEL_MAX_LANES];

	int            fl_count;
	uint32_t       fl_slot_to_bi[ACCEL_MAX_LANES];
	const uint8_t *fl_srcs[ACCEL_MAX_LANES];
	uint8_t       *fl_dsts[ACCEL_MAX_LANES];
	size_t         fl_caps[ACCEL_MAX_LANES];
	size_t         fl_out_lens[ACCEL_MAX_LANES];
} batch_slot_t;

static int batch_slot_alloc(batch_slot_t *s, uint32_t hunkbytes, size_t base_hunk_bytes, size_t comp_cap) {
	memset(s, 0, sizeof(*s));
	void *m0 = NULL, *m1 = NULL, *m2 = NULL, *m3 = NULL, *m4 = NULL;
	if (posix_memalign(&m0, 32, (size_t)ACCEL_MAX_LANES * hunkbytes) != 0 ||
	    posix_memalign(&m1, 32, (size_t)ACCEL_MAX_LANES * base_hunk_bytes) != 0 ||
	    posix_memalign(&m2, 32, (size_t)ACCEL_MAX_LANES * comp_cap) != 0 ||
	    posix_memalign(&m3, 32, (size_t)ACCEL_MAX_LANES * comp_cap) != 0 ||
	    posix_memalign(&m4, 32, (size_t)ACCEL_MAX_LANES * base_hunk_bytes) != 0 ||
	    !m0 || !m1 || !m2 || !m3 || !m4) {
		free(m0); free(m1); free(m2); free(m3); free(m4);
		return -1;
	}
	s->hunk_raw    = (uint8_t *)m0;
	s->base_buf    = (uint8_t *)m1;
	s->comp_cdzs   = (uint8_t *)m2;
	s->comp_cdfl   = (uint8_t *)m3;
	s->zstd_in_buf = (uint8_t *)m4;
	return 0;
}

static void batch_slot_free(batch_slot_t *s) {
	free(s->hunk_raw);
	free(s->base_buf);
	free(s->zstd_in_buf);
	free(s->comp_cdzs);
	free(s->comp_cdfl);
	memset(s, 0, sizeof(*s));
}

static void expand_base_to_hunk_raw(uint8_t *hptr, const uint8_t *bptr, uint32_t fph) {
	for (uint32_t f = 0; f < fph; f++) {
		uint8_t *dst = hptr + f * CD_FRAME_SIZE;
		memcpy(dst, bptr + f * CD_MAX_SECTOR_DATA, CD_MAX_SECTOR_DATA);
		memset(dst + CD_MAX_SECTOR_DATA, 0, CD_MAX_SUBCODE_DATA);
	}
}

// ============================================================================
// Dual-Core ARM Worker (parallelizes Stage A dedup+ECC AND SW libFLAC encode
// across both ARM Cortex-A9 cores on MiSTer / SuperStation One!)
// ============================================================================

enum {
	PW_JOB_PREP = 0,
	PW_JOB_FLAC = 1
};

typedef struct {
	int           job_type;
	batch_slot_t *cur;
	uint32_t      bi_start;
	uint32_t      bi_end;
	uint32_t      fph;
	uint32_t      hunkbytes;
	size_t        base_hunk_bytes;
	uint32_t      dedup_seed;
	int           audio_codec;
	int           need_hunk_raw;
	int           need_sw_crc16;
	int           need_sw_ecc_clear;

	// SW FLAC job fields
	int                  fl_start;
	int                  fl_end;
	size_t               comp_cap;
	FLAC__StreamEncoder *flac_enc;
	FLAC__int32         *pcm_buf;
	uint8_t             *sub_buf;
	const uint8_t       *zero_sub_deflate;
	size_t               zero_sub_deflate_len;

	int           work_ready;
	int           stop;
	int           started;
	pthread_mutex_t mu;
	pthread_cond_t  cv_work;
	pthread_cond_t  cv_done;
	pthread_t       tid;
} prep_worker_t;

static void flac_hunk_range(batch_slot_t *cur, int fi_start, int fi_end,
                            uint32_t fph, uint32_t hunkbytes, size_t comp_cap,
                            FLAC__StreamEncoder *enc, FLAC__int32 *pcm_buf,
                            uint8_t *sub_buf,
                            const uint8_t *zero_sub_deflate, size_t zero_sub_deflate_len) {
	for (int fi = fi_start; fi < fi_end; fi++) {
		uint32_t bi = cur->fl_slot_to_bi[fi];
		const uint8_t *hptr = cur->hunk_raw + (size_t)bi * hunkbytes;
		uint8_t *cdfl_dst = cur->fl_dsts[fi];
		size_t flen = encode_cdfl_hunk(
			enc, hptr, fph, cdfl_dst, comp_cap,
			pcm_buf, sub_buf, zero_sub_deflate, zero_sub_deflate_len, 1);
		if (flen > 0 && flen < cur->best_len[bi]) {
			cur->best_len[bi]  = flen;
			cur->best_type[bi] = COMP_TYPE_1; // cdfl
			cur->best_ptr[bi]  = cdfl_dst;
		}
	}
}

static void prep_hunk_range(batch_slot_t *cur, uint32_t bi_start, uint32_t bi_end,
                            uint32_t fph, uint32_t hunkbytes, size_t base_hunk_bytes,
                            uint32_t dedup_seed,
                            int audio_codec, int need_hunk_raw, int need_sw_crc16,
                            int need_sw_ecc_clear) {
	for (uint32_t bi = bi_start; bi < bi_end; bi++) {
		const uint8_t *bptr = cur->base_buf + (size_t)bi * base_hunk_bytes;
		uint32_t salt = dedup_seed ^ ((cur->valid_frames[bi] == fph) ? 0U : (0x9E3779B9U ^ cur->valid_frames[bi]));
		dedup_hash128_fast(bptr, base_hunk_bytes, salt, &cur->dh0[bi], &cur->dh1[bi]);

		if (need_hunk_raw) {
			uint8_t *hptr = cur->hunk_raw + (size_t)bi * hunkbytes;
			expand_base_to_hunk_raw(hptr, bptr, fph);
			if (need_sw_crc16) {
				cur->crc16[bi] = calc_crc16(hptr, hunkbytes);
			}
		}

		// Compute ECC bitmask using fast 4-wide SWAR verifier (skip pure audio FLAC hunks)
		uint8_t emask = 0;
		if (!cur->all_audio[bi] || audio_codec == AUDIO_CODEC_ZSTD) {
			if (need_sw_ecc_clear) {
				uint8_t *zptr = cur->zstd_in_buf + (size_t)bi * base_hunk_bytes;
				memcpy(zptr, bptr, base_hunk_bytes);
				for (uint32_t f = 0; f < fph; f++) {
					uint8_t *sec = zptr + f * CD_MAX_SECTOR_DATA;
					if (memcmp(sec, s_cd_sync, 12) == 0 && ecc_verify_fast(sec)) {
						emask |= (uint8_t)(1U << f);
						memset(sec, 0, 12);
						ecc_clear(sec);
					}
				}
			} else {
				for (uint32_t f = 0; f < fph; f++) {
					const uint8_t *sec = bptr + f * CD_MAX_SECTOR_DATA;
					if (memcmp(sec, s_cd_sync, 12) == 0 && ecc_verify_fast(sec)) {
						emask |= (uint8_t)(1U << f);
					}
				}
			}
		}
		cur->ecc_mask[bi] = emask;
	}
}

static void *pw_thread_main(void *arg) {
	prep_worker_t *pw = (prep_worker_t *)arg;
	pthread_mutex_lock(&pw->mu);
	for (;;) {
		while (!pw->work_ready && !pw->stop) {
			pthread_cond_wait(&pw->cv_work, &pw->mu);
		}
		if (!pw->work_ready && pw->stop) break;

		int job = pw->job_type;
		batch_slot_t *cur = pw->cur;
		uint32_t fph = pw->fph, hb = pw->hunkbytes;
		if (job == PW_JOB_FLAC) {
			int fs = pw->fl_start, fe = pw->fl_end;
			size_t cc = pw->comp_cap;
			FLAC__StreamEncoder *fenc = pw->flac_enc;
			FLAC__int32 *pbuf = pw->pcm_buf;
			uint8_t *sbuf = pw->sub_buf;
			const uint8_t *zsd = pw->zero_sub_deflate;
			size_t zsd_len = pw->zero_sub_deflate_len;
			pthread_mutex_unlock(&pw->mu);

			flac_hunk_range(cur, fs, fe, fph, hb, cc, fenc, pbuf, sbuf, zsd, zsd_len);
		} else {
			uint32_t bs = pw->bi_start, be = pw->bi_end;
			uint32_t dseed = pw->dedup_seed;
			size_t   bhb = pw->base_hunk_bytes;
			int ac = pw->audio_codec, nhr = pw->need_hunk_raw;
			int nsc = pw->need_sw_crc16, nsec = pw->need_sw_ecc_clear;
			pthread_mutex_unlock(&pw->mu);

			prep_hunk_range(cur, bs, be, fph, hb, bhb, dseed, ac, nhr, nsc, nsec);
		}

		pthread_mutex_lock(&pw->mu);
		pw->work_ready = 0;
		pthread_cond_signal(&pw->cv_done);
	}
	pthread_mutex_unlock(&pw->mu);
	return NULL;
}

static void pw_init(prep_worker_t *pw) {
	memset(pw, 0, sizeof(*pw));
	pthread_mutex_init(&pw->mu, NULL);
	pthread_cond_init(&pw->cv_work, NULL);
	pthread_cond_init(&pw->cv_done, NULL);
	if (pthread_create(&pw->tid, NULL, pw_thread_main, pw) == 0) {
		pw->started = 1;
	}
}

static void pw_destroy(prep_worker_t *pw) {
	if (pw->started) {
		pthread_mutex_lock(&pw->mu);
		pw->stop = 1;
		pthread_cond_signal(&pw->cv_work);
		pthread_mutex_unlock(&pw->mu);
		pthread_join(pw->tid, NULL);
		pw->started = 0;
	}
	pthread_cond_destroy(&pw->cv_done);
	pthread_cond_destroy(&pw->cv_work);
	pthread_mutex_destroy(&pw->mu);
}

static void pw_run_batch(prep_worker_t *pw, batch_slot_t *cur, uint32_t B,
                         uint32_t fph, uint32_t hunkbytes, size_t base_hunk_bytes,
                         uint32_t dedup_seed,
                         int audio_codec, int need_hunk_raw, int need_sw_crc16,
                         int need_sw_ecc_clear) {
	if (pw->started && B >= 2U) {
		uint32_t mid = B / 2U;
		pthread_mutex_lock(&pw->mu);
		pw->job_type          = PW_JOB_PREP;
		pw->cur               = cur;
		pw->bi_start          = mid;
		pw->bi_end            = B;
		pw->fph               = fph;
		pw->hunkbytes         = hunkbytes;
		pw->base_hunk_bytes   = base_hunk_bytes;
		pw->dedup_seed        = dedup_seed;
		pw->audio_codec       = audio_codec;
		pw->need_hunk_raw     = need_hunk_raw;
		pw->need_sw_crc16     = need_sw_crc16;
		pw->need_sw_ecc_clear = need_sw_ecc_clear;
		pw->work_ready        = 1;
		pthread_cond_signal(&pw->cv_work);
		pthread_mutex_unlock(&pw->mu);

		// Main thread processes first half on Core 0 while worker processes second half on Core 1!
		prep_hunk_range(cur, 0, mid, fph, hunkbytes, base_hunk_bytes, dedup_seed,
		                audio_codec, need_hunk_raw, need_sw_crc16, need_sw_ecc_clear);

		pthread_mutex_lock(&pw->mu);
		while (pw->work_ready) {
			pthread_cond_wait(&pw->cv_done, &pw->mu);
		}
		pthread_mutex_unlock(&pw->mu);
	} else {
		prep_hunk_range(cur, 0, B, fph, hunkbytes, base_hunk_bytes, dedup_seed,
		                audio_codec, need_hunk_raw, need_sw_crc16, need_sw_ecc_clear);
	}
	cur->hunk_raw_valid = need_hunk_raw;
}

static void pw_run_arm_flac(prep_worker_t *pw, batch_slot_t *cur,
                            uint32_t fph, uint32_t hunkbytes, size_t comp_cap,
                            FLAC__StreamEncoder *enc1, FLAC__int32 *pcm1,
                            FLAC__StreamEncoder *enc2, FLAC__int32 *pcm2,
                            uint8_t *sub_buf,
                            const uint8_t *zero_sub_deflate, size_t zero_sub_deflate_len) {
	if (pw->started && cur->fl_count >= 2 && enc2 && pcm2) {
		int mid = cur->fl_count / 2;
		pthread_mutex_lock(&pw->mu);
		pw->job_type             = PW_JOB_FLAC;
		pw->cur                  = cur;
		pw->fl_start             = mid;
		pw->fl_end               = cur->fl_count;
		pw->fph                  = fph;
		pw->hunkbytes            = hunkbytes;
		pw->comp_cap             = comp_cap;
		pw->flac_enc             = enc2;
		pw->pcm_buf              = pcm2;
		pw->sub_buf              = sub_buf;
		pw->zero_sub_deflate     = zero_sub_deflate;
		pw->zero_sub_deflate_len = zero_sub_deflate_len;
		pw->work_ready           = 1;
		pthread_cond_signal(&pw->cv_work);
		pthread_mutex_unlock(&pw->mu);

		// Core 0 encodes [0, mid) while Core 1 encodes [mid, fl_count) in parallel!
		flac_hunk_range(cur, 0, mid, fph, hunkbytes, comp_cap,
		                enc1, pcm1, sub_buf, zero_sub_deflate, zero_sub_deflate_len);

		pthread_mutex_lock(&pw->mu);
		while (pw->work_ready) {
			pthread_cond_wait(&pw->cv_done, &pw->mu);
		}
		pthread_mutex_unlock(&pw->mu);
	} else {
		flac_hunk_range(cur, 0, cur->fl_count, fph, hunkbytes, comp_cap,
		                enc1, pcm1, sub_buf, zero_sub_deflate, zero_sub_deflate_len);
	}
}

static int finalize_and_commit_slot(batch_slot_t *s,
                                    int zstd_ok,
                                    uint32_t fph,
                                    uint32_t hunkbytes,
                                    size_t base_hunk_bytes,
                                    uint32_t ecc_bytes,
                                    uint32_t header_bytes,
                                    size_t comp_cap,
                                    const uint8_t *zero_sub_zstd,
                                    size_t zero_sub_zstd_len,
                                    async_writer_t *aw,
                                    hunk_entry_t *hunk_map,
                                    uint64_t *file_offset_io,
                                    uint32_t *max_comp_len_io,
                                    chd_telemetry_t *telem_out,
                                    char *errbuf, size_t errlen) {
	if (zstd_ok && s->z_count > 0) {
		for (int zi = 0; zi < s->z_count; zi++) {
			uint32_t bi       = s->z_slot_to_bi[zi];
			uint8_t *cdzs_buf = s->comp_cdzs + (size_t)bi * comp_cap;
			uint8_t *cdzs_hdr = cdzs_buf + 32U - header_bytes;
			size_t base_clen  = s->z_out_lens[zi];
			if (base_clen > 0 && base_clen <= 0xFFFFU) {
				put_be16(cdzs_hdr + ecc_bytes, (uint16_t)base_clen);
				memcpy(cdzs_buf + 32U + base_clen, zero_sub_zstd, zero_sub_zstd_len);
				size_t total_cdzs = header_bytes + base_clen + zero_sub_zstd_len;
				if (total_cdzs < s->best_len[bi]) {
					s->best_len[bi]  = total_cdzs;
					s->best_type[bi] = COMP_TYPE_0; // cdzs
					s->best_ptr[bi]  = cdzs_hdr;
				}
			}
		}
	}

	for (uint32_t bi = 0; bi < s->B; bi++) {
		uint32_t h = s->h_base + bi;
		if (s->is_self[bi]) {
			hunk_map[h].type   = COMP_SELF;
			hunk_map[h].length = 0;
			hunk_map[h].offset = s->self_ref[bi];
			hunk_map[h].crc16  = 0;
			telem_out->hunks_self++;
			telem_out->hunks_done = h + 1;
			continue;
		}

		// Lazy raw-frame expansion only if an incompressible/error hunk falls back to COMP_NONE
		if (s->best_type[bi] == COMP_NONE && !s->hunk_raw_valid) {
			uint8_t *hptr = s->hunk_raw + (size_t)bi * hunkbytes;
			expand_base_to_hunk_raw(hptr, s->base_buf + (size_t)bi * base_hunk_bytes, fph);
			s->best_ptr[bi] = hptr;
		}

		if (aw_append(aw, s->best_ptr[bi], s->best_len[bi], &telem_out->disk_write_ns) != 0) {
			snprintf(errbuf, errlen, "Write failed at hunk %u: %s", h, strerror(errno));
			return -1;
		}

		hunk_map[h].type   = s->best_type[bi];
		hunk_map[h].length = (uint32_t)s->best_len[bi];
		hunk_map[h].offset = *file_offset_io;
		hunk_map[h].crc16  = s->crc16[bi];
		*file_offset_io   += s->best_len[bi];

		if (s->best_type[bi] != COMP_NONE && s->best_len[bi] > *max_comp_len_io) {
			*max_comp_len_io = (uint32_t)s->best_len[bi];
		}

		if (s->best_type[bi] == COMP_TYPE_0)      telem_out->hunks_cdzs++;
		else if (s->best_type[bi] == COMP_TYPE_1) telem_out->hunks_cdfl++;
		else                                      telem_out->hunks_none++;
		telem_out->hunks_done = h + 1;
	}
	return 0;
}

static void telem_add_fpga(chd_telemetry_t *t, const accel_backend_t *a, uint64_t *hw_bucket) {
	if (!t || !a) return;
	uint64_t dwr = a->last_ddr_wr_ns;
	uint64_t drd = a->last_ddr_rd_ns;
	uint64_t hw  = a->last_hw_wait_ns;
	t->fpga_ddr_wr_ns += dwr;
	t->fpga_ddr_rd_ns += drd;
	if (hw_bucket) *hw_bucket += hw;
	t->fpga_wait_ns += (dwr + drd + hw);
}

static int collect_inflight_slot(accel_backend_t *accel, batch_slot_t *inflight,
                                 chd_telemetry_t *telem_out) {
	if (inflight->is_fused) {
		int cret = accel_zstd_sha_batch_collect(
			accel,
			inflight->z_dsts_by_slot,
			inflight->z_caps_by_slot,
			inflight->z_out_lens_by_slot,
			inflight->crc16);
		telem_add_fpga(telem_out, accel,
		               (inflight->zstd_mask != 0) ? &telem_out->fpga_zstd_ns : &telem_out->fpga_sha1_ns);
		if (cret == 0) {
			for (int zi = 0; zi < inflight->z_count; zi++) {
				uint32_t bi = inflight->z_slot_to_bi[zi];
				inflight->z_out_lens[zi] = inflight->z_out_lens_by_slot[bi];
			}
		}
		return cret;
	} else {
		int cret = accel_zstd_batch_collect(
			accel, inflight->z_dsts, inflight->z_caps, inflight->z_out_lens);
		telem_add_fpga(telem_out, accel, &telem_out->fpga_zstd_ns);
		return cret;
	}
}

static int mkdir_p(const char *path) {
	char tmp[CUE_PATH_MAX];
	int n = snprintf(tmp, sizeof(tmp), "%s", path);
	if (n < 0 || (size_t)n >= sizeof(tmp)) return -1;
	size_t len = (size_t)n;
	if (len == 0) return -1;
	while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
	return 0;
}

static chd_convert_result_t chd_convert_disc_internal(const cue_disc_t *disc,
                                                      cd_drive_t *cd_drv,
                                                      const chd_convert_opts_t *opts,
                                                      accel_backend_t *accel,
                                                      chd_telemetry_t *telem_out,
                                                      chd_progress_cb progress_cb,
                                                      void *progress_userdata,
                                                      char *out_chd_path, size_t out_chd_path_sz,
                                                      char *errbuf, size_t errlen) {
	telemetry_reset(telem_out);
	init_crc_tables();

	if (!disc || disc->num_tracks <= 0 || disc->num_tracks > CUE_MAX_TRACKS ||
	    disc->total_frames == 0 || disc->total_frames > CUE_MAX_TOTAL_FRAMES) {
		snprintf(errbuf, errlen, "Invalid disc geometry (tracks=%d, frames=%u)",
		         disc ? disc->num_tracks : 0, disc ? disc->total_frames : 0U);
		return CONVERT_ERROR;
	}

	int created_rip_dir = 0;
	int cancelled       = 0;
	if (cd_drv != NULL) {
		struct stat dir_st;
		int dir_existed = (stat(disc->base_dir, &dir_st) == 0);
		if (mkdir_p(disc->base_dir) != 0) {
			snprintf(errbuf, errlen, "Cannot create destination folder '%s': %s",
			         disc->base_dir, strerror(errno));
			return CONVERT_ERROR;
		}
		if (!dir_existed) created_rip_dir = 1;
	}

	char final_path[CUE_PATH_MAX];
	char tmp_path[CUE_PATH_MAX];
	int fn = snprintf(final_path, sizeof(final_path), "%s/%s.chd", disc->base_dir, disc->disc_name);
	if (fn < 0 || (size_t)fn >= sizeof(final_path)) {
		snprintf(errbuf, errlen, "Output CHD path exceeds maximum length");
		return CONVERT_ERROR;
	}
	if (out_chd_path && out_chd_path_sz > 0) {
		snprintf(out_chd_path, out_chd_path_sz, "%s", final_path);
	}

	// Skip if output .chd already exists and overwrite == 0
	struct stat st;
	if (!opts->overwrite && lstat(final_path, &st) == 0) {
		if (opts->delete_if_chd_exists && cd_drv == NULL) {
			if (!S_ISREG(st.st_mode)) {
				snprintf(errbuf, errlen, "Existing path '%s' is not a regular file (originals preserved)", final_path);
				return CONVERT_ERROR;
			}
			// Verify the existing CHD actually matches the source disc's rawsha1
			// before deleting any original .cue/.bin/.iso files!
			uint8_t src_rawsha1[20];
			char verr[200] = {0};
			int src_rc = compute_source_disc_rawsha1(disc, src_rawsha1,
			                                         opts->cancel_cb, opts->cancel_userdata,
			                                         verr, sizeof(verr));
			if (src_rc == 1) {
				return CONVERT_CANCELLED;
			}
			if (src_rc != 0) {
				snprintf(errbuf, errlen, "Source verification read failed (originals preserved): %s", verr);
				return CONVERT_ERROR;
			}
			int ver_rc = verify_chd_file(final_path, src_rawsha1, NULL, accel, telem_out,
			                             progress_cb, progress_userdata,
			                             opts->cancel_cb, opts->cancel_userdata,
			                             verr, sizeof(verr));
			if (ver_rc == 1) {
				return CONVERT_CANCELLED;
			}
			if (ver_rc != 0) {
				snprintf(errbuf, errlen, "Existing CHD invalid or does not match source (originals preserved): %s", verr);
				return CONVERT_ERROR;
			}
			delete_disc_originals(disc);
			telem_out->chd_bytes_out = (uint64_t)st.st_size;
			telem_out->end_ns = telemetry_now_ns();
			return CONVERT_SKIPPED_DELETED;
		}
		return CONVERT_SKIPPED_EXISTS;
	}

	uint32_t fph = (opts->frames_per_hunk == 4) ? 4U : 8U;
	uint32_t hunkbytes = fph * CD_FRAME_SIZE;
	uint64_t logicalbytes = (uint64_t)disc->total_frames * (uint64_t)CD_FRAME_SIZE;
	uint64_t total_hunks64 = (logicalbytes + hunkbytes - 1ULL) / hunkbytes;
	if (total_hunks64 == 0 || total_hunks64 > UINT32_MAX ||
	    total_hunks64 > (uint64_t)(SIZE_MAX / 16U)) {
		snprintf(errbuf, errlen, "Disc hunk count out of supported range");
		return CONVERT_ERROR;
	}
	uint32_t total_hunks = (uint32_t)total_hunks64;
	const uint32_t dedup_seed = random_u32();

	telem_out->raw_bytes_in = logicalbytes;
	telem_out->total_hunks  = total_hunks;

	// Open all referenced .bin files (or attach optical drive) with async double-buffered reader
	bin_reader_t br;
	if (bin_reader_init_ex(&br, disc, cd_drv, errbuf, errlen) != 0) {
		return CONVERT_ERROR;
	}

	// Open unique temp CHD with O_EXCL | O_NOFOLLOW + async double-buffered raw-FD writer
	async_writer_t aw;
	tmp_path[0] = '\0';
	if (aw_open_unique(&aw, disc->base_dir, disc->disc_name,
	                   tmp_path, sizeof(tmp_path), errbuf, errlen) != 0) {
		bin_reader_close(&br);
		return CONVERT_ERROR;
	}

	// Reserve 124-byte CHD v5 header at offset 0
	uint8_t header_buf[CHD_V5_HEADER_LEN];
	memset(header_buf, 0, sizeof(header_buf));
	if (aw_append(&aw, header_buf, sizeof(header_buf), &telem_out->disk_write_ns) != 0) {
		snprintf(errbuf, errlen, "Write failed on CHD header: %s", strerror(errno));
		aw_abort(&aw);
		unlink(tmp_path);
		bin_reader_close(&br);
		return CONVERT_ERROR;
	}
	uint64_t file_offset = CHD_V5_HEADER_LEN;
	uint64_t first_hunk_offset = file_offset;

	// Allocate 2 double-buffered 4-hunk batch slots (enables full ARM <-> FPGA overlap!)
	const size_t  base_hunk_bytes = (size_t)fph * CD_MAX_SECTOR_DATA;
	const size_t  comp_cap        = (hunkbytes + 4096U + 31U) & ~((size_t)31U);
	batch_slot_t  slots[2];
	batch_slot_t *inflight   = NULL;
	memset(slots, 0, sizeof(slots));
	uint8_t      *sub_buf    = (uint8_t *)malloc(fph * CD_MAX_SUBCODE_DATA);
	FLAC__int32  *pcm_buf    = (FLAC__int32 *)malloc(fph * (CD_MAX_SECTOR_DATA / 2) * sizeof(FLAC__int32));
	FLAC__int32  *pcm_buf2   = (FLAC__int32 *)malloc(fph * (CD_MAX_SECTOR_DATA / 2) * sizeof(FLAC__int32));
	hunk_entry_t *hunk_map   = (hunk_entry_t *)calloc(total_hunks, sizeof(hunk_entry_t));
	ZSTD_CCtx    *sub_cctx   = ZSTD_createCCtx();
	FLAC__StreamEncoder *arm_flac_enc  = FLAC__stream_encoder_new();
	FLAC__StreamEncoder *arm_flac_enc2 = FLAC__stream_encoder_new();

	dedup_table_t dedup;
	memset(&dedup, 0, sizeof(dedup));
	prep_worker_t pw;
	memset(&pw, 0, sizeof(pw));

	if (batch_slot_alloc(&slots[0], hunkbytes, base_hunk_bytes, comp_cap) != 0 ||
	    batch_slot_alloc(&slots[1], hunkbytes, base_hunk_bytes, comp_cap) != 0 ||
	    !sub_buf || !pcm_buf || !pcm_buf2 || !hunk_map || !sub_cctx || dedup_init(&dedup, total_hunks) != 0) {
		snprintf(errbuf, errlen, "Out of memory allocating CHD buffers");
		goto fail;
	}
	pw_init(&pw);

	// Precompute compressed zero-subcode blobs (for 99.9% of .bin/.cue hunks!)
	memset(sub_buf, 0, fph * CD_MAX_SUBCODE_DATA);
	uint8_t zero_sub_zstd[128];
	size_t  zero_sub_zstd_len = ZSTD_compressCCtx(
		sub_cctx, zero_sub_zstd, sizeof(zero_sub_zstd),
		sub_buf, fph * CD_MAX_SUBCODE_DATA, opts->zstd_level);
	uint8_t zero_sub_deflate[128];
	size_t  zero_sub_deflate_len = tdefl_compress_mem_to_mem(
		zero_sub_deflate, sizeof(zero_sub_deflate),
		sub_buf, fph * CD_MAX_SUBCODE_DATA, TDEFL_DEFAULT_MAX_PROBES);
	if (ZSTD_isError(zero_sub_zstd_len) || zero_sub_deflate_len == 0) {
		snprintf(errbuf, errlen, "Failed to precompute zero subcode blobs");
		goto fail;
	}

	// Sequential frame cursor across tracks
	int      cur_track    = 0;
	uint32_t track_frame  = 0;
	uint8_t  sector_tmp[2352];

	// Initialize streaming SHA-1 (FPGA hardware SHA-1 when available, else ARM SW)
	sha1_ctx_t disc_sha;
	int use_hw_sha1 = 0;
	if (accel && accel->fpga_has_sha1) {
		int used_fpga = 0;
		if (accel_sha1_init(accel, &used_fpga) == 0 && used_fpga) {
			use_hw_sha1 = 1;
		}
		telem_add_fpga(telem_out, accel, &telem_out->fpga_sha1_ns);
	}
	if (!use_hw_sha1) {
		sha1_init(&disc_sha);
	}
	const int use_hw_flac  = (accel && accel->fpga_has_flac && (fph == 4U || fph == 8U)) ? 1 : 0;
	const int use_hw_fused = (use_hw_sha1 && accel && accel->fpga_has_fused && (fph == 4U || fph == 8U)) ? 1 : 0;

	uint32_t batch_max = ACCEL_MAX_LANES;
	if (accel && accel->fpga_has_zstd && accel->fpga_lanes > 0 && accel->fpga_lanes < ACCEL_MAX_LANES) {
		batch_max = accel->fpga_lanes;
	}

	uint64_t last_cb_ns = telemetry_now_ns();
	uint32_t max_comp_len = 0;

	const uint32_t ecc_bytes    = (fph + 7U) / 8U;
	const uint32_t header_bytes = ecc_bytes + 2U;

	int           cur_slot_idx = 0;

	for (uint32_t h_base = 0; h_base < total_hunks; ) {
		uint32_t B = total_hunks - h_base;
		if (B > batch_max) B = batch_max;

		batch_slot_t *cur = &slots[cur_slot_idx];
		cur_slot_idx ^= 1;

		cur->h_base         = h_base;
		cur->B              = B;
		cur->all_full_hunks = 1;
		cur->is_fused       = 0;
		cur->hunk_raw_valid = 0;
		cur->zstd_mask      = 0;
		cur->z_count        = 0;
		cur->fl_count       = 0;

		// -----------------------------------------------------------------
		// STAGE A1 (OVERLAPPED WHILE `inflight` RUNS ON CYCLONE V!):
		//   Pull B hunks directly into 32B-aligned `base_buf` (no extra copy!)
		// -----------------------------------------------------------------
		int has_audio_flac = 0;
		for (uint32_t bi = 0; bi < B; bi++) {
			uint8_t *bptr = cur->base_buf + (size_t)bi * base_hunk_bytes;
			uint8_t *hptr = cur->hunk_raw + (size_t)bi * hunkbytes;
			cur->all_audio[bi]    = 1;
			cur->valid_frames[bi] = 0;
			cur->is_self[bi]      = 0;
			cur->self_ref[bi]     = 0;
			cur->crc16[bi]        = 0;
			cur->ecc_mask[bi]     = 0;
			cur->best_type[bi]    = COMP_NONE;
			cur->best_len[bi]     = hunkbytes;
			cur->best_ptr[bi]     = hptr;
			cur->raw_base_srcs[bi]= bptr;
			cur->z_dsts_by_slot[bi]     = NULL;
			cur->z_caps_by_slot[bi]     = 0;
			cur->z_out_lens_by_slot[bi] = 0;

			for (uint32_t f = 0; f < fph; f++) {
				uint8_t *dst_sec = bptr + f * CD_MAX_SECTOR_DATA;

				while (cur_track < disc->num_tracks &&
				       track_frame >= disc->tracks[cur_track].frames + disc->tracks[cur_track].pad_frames) {
					cur_track++;
					track_frame = 0;
				}
				if (cur_track >= disc->num_tracks) {
					memset(dst_sec, 0, CD_MAX_SECTOR_DATA);
					cur->all_audio[bi] = 0;
					continue;
				}

				cur->valid_frames[bi]++;
				const cue_track_t *tr = &disc->tracks[cur_track];
				if (tr->type != TRACK_AUDIO) cur->all_audio[bi] = 0;

				if (track_frame < tr->frames) {
					uint64_t want_off = tr->file_offset_bytes + (uint64_t)track_frame * tr->sector_size;
					if (tr->type == TRACK_AUDIO) {
						if (bin_reader_read(&br, tr->file_index, want_off,
						                    sector_tmp, tr->sector_size, &telem_out->disk_read_ns) != 0) {
							if (cd_drv && br.cd_err[0]) {
								snprintf(errbuf, errlen, "%s", br.cd_err);
							} else {
								snprintf(errbuf, errlen, "Read failed on '%s' at offset %" PRIu64,
								         disc->files[tr->file_index].path, want_off);
							}
							goto fail;
						}
						uint64_t ep0 = telemetry_now_ns();
						// CHD v5 stores CDDA samples big-endian (chdman convention)
						byteswap_cdda_sector(dst_sec, sector_tmp);
						telem_out->prep_ecc_ns += (telemetry_now_ns() - ep0);
					} else {
						// Direct read into base_buf (zero intermediate copy for 2352B sectors!)
						if (bin_reader_read(&br, tr->file_index, want_off,
						                    dst_sec, tr->sector_size, &telem_out->disk_read_ns) != 0) {
							if (cd_drv && br.cd_err[0]) {
								snprintf(errbuf, errlen, "%s", br.cd_err);
							} else {
								snprintf(errbuf, errlen, "Read failed on '%s' at offset %" PRIu64,
								         disc->files[tr->file_index].path, want_off);
							}
							goto fail;
						}
						if (tr->sector_size < CD_MAX_SECTOR_DATA) {
							memset(dst_sec + tr->sector_size, 0, CD_MAX_SECTOR_DATA - tr->sector_size);
						}
					}
				} else {
					memset(dst_sec, 0, CD_MAX_SECTOR_DATA);
				}
				track_frame++;
			}

			if (cur->valid_frames[bi] != fph) cur->all_full_hunks = 0;
			if (cur->all_audio[bi] && opts->audio_codec == AUDIO_CODEC_FLAC) has_audio_flac = 1;
		}

		// -----------------------------------------------------------------
		// STAGE A2: Dual-Core Parallel Dedup Hash + SWAR ECC Verify
		//   When v1.6 fused FPGA is active (full non-FLAC batch):
		//     - NO hunk_raw expansion (FPGA synthesizes 96B zero subcodes!)
		//     - NO ecc_clear copy (FPGA zeros sync + P/Q ECC on-the-fly!)
		// -----------------------------------------------------------------
		const int use_fused_cur = (use_hw_fused && cur->all_full_hunks && !has_audio_flac) ? 1 : 0;
		{
			uint64_t dp0 = telemetry_now_ns();
			pw_run_batch(&pw, cur, B, fph, hunkbytes, base_hunk_bytes,
			             dedup_seed,
			             opts->audio_codec,
			             !use_fused_cur,              // need_hunk_raw
			             !use_hw_sha1,                // need_sw_crc16
			             !use_fused_cur);             // need_sw_ecc_clear

			// Sequential in-order dedup table lookup & codec slot setup
			for (uint32_t bi = 0; bi < B; bi++) {
				uint32_t h = h_base + bi;
				uint32_t prev_hunk = dedup_lookup_or_insert(&dedup, cur->dh0[bi], cur->dh1[bi], h);
				if (prev_hunk != UINT32_MAX) {
					cur->is_self[bi]  = 1;
					cur->self_ref[bi] = prev_hunk;
					continue;
				}

				// Audio hunk FLAC path (only when !use_fused_cur; queued for HW or dual-core SW FLAC)
				if (cur->all_audio[bi] && opts->audio_codec == AUDIO_CODEC_FLAC) {
					uint8_t *cdfl_dst = cur->comp_cdfl + (size_t)bi * comp_cap;
					int fi = cur->fl_count++;
					cur->fl_slot_to_bi[fi] = bi;
					cur->fl_srcs[fi]       = cur->base_buf + (size_t)bi * base_hunk_bytes;
					cur->fl_dsts[fi]       = cdfl_dst;
					cur->fl_caps[fi]       = comp_cap - zero_sub_deflate_len;
					cur->fl_out_lens[fi]   = 0;
				}

				// Setup Zstd (cdzs) header & destination slot
				if (!cur->all_audio[bi] || opts->audio_codec == AUDIO_CODEC_ZSTD) {
					uint8_t *cdzs_buf = cur->comp_cdzs + (size_t)bi * comp_cap;
					uint8_t *cdzs_hdr = cdzs_buf + 32U - header_bytes;
					memset(cdzs_hdr, 0, ecc_bytes);
					cdzs_hdr[0] = cur->ecc_mask[bi];

					int zi = cur->z_count++;
					cur->z_slot_to_bi[zi]      = bi;
					cur->z_srcs[zi]            = cur->zstd_in_buf + (size_t)bi * base_hunk_bytes;
					cur->z_lens[zi]            = base_hunk_bytes;
					cur->z_dsts[zi]            = cdzs_buf + 32U; // 32B-aligned for AXI ldmia bursts!
					cur->z_caps[zi]            = comp_cap - 32U - zero_sub_zstd_len;
					cur->z_out_lens[zi]        = 0;
					cur->zstd_mask            |= (uint8_t)(1U << bi);
					cur->z_dsts_by_slot[bi]    = cdzs_buf + 32U;
					cur->z_caps_by_slot[bi]    = comp_cap - 32U - zero_sub_zstd_len;
				}
			}
			telem_out->prep_ecc_ns += (telemetry_now_ns() - dp0);
		}

		// -----------------------------------------------------------------
		// STAGE B: Collect previous in-flight FPGA batch & commit to writer
		// -----------------------------------------------------------------
		if (inflight != NULL) {
			int cret = collect_inflight_slot(accel, inflight, telem_out);
			if (finalize_and_commit_slot(inflight, cret == 0,
			                             fph, hunkbytes, base_hunk_bytes,
			                             ecc_bytes, header_bytes, comp_cap,
			                             zero_sub_zstd, zero_sub_zstd_len,
			                             &aw, hunk_map, &file_offset, &max_comp_len,
			                             telem_out, errbuf, errlen) != 0) {
				goto fail;
			}
			inflight = NULL;
		}

		// Safe window (FPGA mailbox is idle between STAGE B collect and STAGE C/D):
		// check for user / Core OSD cancellation and update live HDMI/CLI progress!
		if (check_cancelled(opts->cancel_cb, opts->cancel_userdata)) {
			cancelled = 1;
			goto fail;
		}
		{
			uint64_t now = telemetry_now_ns();
			if (progress_cb && (now - last_cb_ns > 200000000ULL)) {
				progress_cb(cd_drv ? "RIPPING" : "CONVERTING", telem_out->hunks_done, total_hunks, telem_out, progress_userdata);
				last_cb_ns = now;
			}
		}

		// -----------------------------------------------------------------
		// STAGE C + D (FAST FUSED v1.6 PATH):
		//   Single DDR3 copy -> async SHA-1 + CRC-16 + ECC-zero + 4-lane Zstd!
		// -----------------------------------------------------------------
		if (use_fused_cur) {
			int sub = accel_zstd_sha_batch_submit(
				accel, (int)B, fph, cur->zstd_mask, cur->raw_base_srcs, cur->ecc_mask);
			telem_add_fpga(telem_out, accel,
			               (cur->zstd_mask != 0) ? &telem_out->fpga_zstd_ns : &telem_out->fpga_sha1_ns);
			if (sub == 1) {
				cur->is_fused = 1;
				inflight = cur;
				h_base += B;
				continue;
			}
			// Fallback if fused submit ever declined: materialize hunk_raw & zstd_in_buf
			for (uint32_t bi = 0; bi < B; bi++) {
				const uint8_t *bptr = cur->base_buf + (size_t)bi * base_hunk_bytes;
				expand_base_to_hunk_raw(cur->hunk_raw + (size_t)bi * hunkbytes, bptr, fph);
				uint8_t *zptr = cur->zstd_in_buf + (size_t)bi * base_hunk_bytes;
				memcpy(zptr, bptr, base_hunk_bytes);
				for (uint32_t f = 0; f < fph; f++) {
					if ((cur->ecc_mask[bi] >> f) & 1U) {
						uint8_t *sec = zptr + f * CD_MAX_SECTOR_DATA;
						memset(sec, 0, 12);
						ecc_clear(sec);
					}
				}
			}
			cur->hunk_raw_valid = 1;
		}

		// -----------------------------------------------------------------
		// STAGE C (LEGACY / AUDIO / PARTIAL / SW): SHA-1 + CRC-16 for `cur`
		// -----------------------------------------------------------------
		if (use_hw_sha1) {
			int used_fpga = 0;
			if (cur->all_full_hunks) {
				if (accel_sha1_update_crc(accel, cur->hunk_raw, (size_t)B * hunkbytes,
				                          0, 1, (uint16_t)hunkbytes,
				                          cur->crc16, NULL, &used_fpga) != 0) {
					snprintf(errbuf, errlen, "FPGA SHA-1/CRC-16 DMA error at hunk %u", h_base);
					goto fail;
				}
				telem_add_fpga(telem_out, accel, &telem_out->fpga_sha1_ns);
			} else {
				for (uint32_t bi = 0; bi < B; bi++) {
					uint8_t *hptr = cur->hunk_raw + (size_t)bi * hunkbytes;
					if (cur->valid_frames[bi] > 0) {
						if (accel_sha1_update_crc(accel, hptr, (size_t)cur->valid_frames[bi] * CD_FRAME_SIZE,
						                          0, 0, 0, NULL, NULL, &used_fpga) != 0) {
							snprintf(errbuf, errlen, "FPGA SHA-1 DMA error at hunk %u", h_base + bi);
							goto fail;
						}
						telem_add_fpga(telem_out, accel, &telem_out->fpga_sha1_ns);
					}
				}
				uint64_t c0 = telemetry_now_ns();
				for (uint32_t bi = 0; bi < B; bi++) {
					cur->crc16[bi] = calc_crc16(cur->hunk_raw + (size_t)bi * hunkbytes, hunkbytes);
				}
				telem_out->prep_ecc_ns += (telemetry_now_ns() - c0);
			}
		} else {
			uint64_t s0 = telemetry_now_ns();
			for (uint32_t bi = 0; bi < B; bi++) {
				if (cur->valid_frames[bi] > 0) {
					sha1_update(&disc_sha, cur->hunk_raw + (size_t)bi * hunkbytes,
					            (size_t)cur->valid_frames[bi] * CD_FRAME_SIZE);
				}
			}
			telem_out->sha1_arm_ns += (telemetry_now_ns() - s0);
		}

		// -----------------------------------------------------------------
		// STAGE C2: Hardware FLAC (v1.5+ FPGA) or Dual-Core ARM SW FLAC
		// -----------------------------------------------------------------
		if (cur->fl_count > 0) {
			int fpga_ok = 0;
			if (use_hw_flac) {
				int used_fpga = 0;
				int fret = accel_flac_batch(accel, cur->fl_count, (fph == 8U) ? 2 : 1,
				                            cur->fl_srcs, cur->fl_dsts, cur->fl_caps,
				                            cur->fl_out_lens, &used_fpga);
				telem_add_fpga(telem_out, accel, &telem_out->fpga_flac_ns);
				if (fret == 0 && used_fpga) {
					fpga_ok = 1;
					for (int fi = 0; fi < cur->fl_count; fi++) {
						uint32_t bi = cur->fl_slot_to_bi[fi];
						uint8_t *cdfl_dst = cur->fl_dsts[fi];
						size_t flen = cur->fl_out_lens[fi];
						if (flen > 0 && flen + zero_sub_deflate_len <= comp_cap) {
							memcpy(cdfl_dst + flen, zero_sub_deflate, zero_sub_deflate_len);
							size_t tot_cdfl = flen + zero_sub_deflate_len;
							if (tot_cdfl < cur->best_len[bi]) {
								cur->best_len[bi]  = tot_cdfl;
								cur->best_type[bi] = COMP_TYPE_1; // cdfl
								cur->best_ptr[bi]  = cdfl_dst;
							}
						}
					}
				}
			}
			if (!fpga_ok) {
				// Dual-core ARM libFLAC encode across both Cortex-A9 cores!
				uint64_t af0 = telemetry_now_ns();
				pw_run_arm_flac(&pw, cur, fph, hunkbytes, comp_cap,
				                arm_flac_enc, pcm_buf,
				                arm_flac_enc2, pcm_buf2,
				                sub_buf, zero_sub_deflate, zero_sub_deflate_len);
				telem_out->flac_arm_ns += (telemetry_now_ns() - af0);
			}
		}

		// -----------------------------------------------------------------
		// STAGE D: Submit `cur` Zstd batch non-blocking to Cyclone V (or SW sync)
		// -----------------------------------------------------------------
		if (cur->z_count > 0 && accel && accel->fpga_has_zstd) {
			int sub = accel_zstd_batch_submit(accel, cur->z_count, cur->z_srcs, cur->z_lens);
			telem_add_fpga(telem_out, accel, &telem_out->fpga_zstd_ns);
			if (sub == 1) {
				// Running asynchronously on FPGA! Loop immediately to prep next batch!
				inflight = cur;
			} else {
				// Fallback to SW sync if batch couldn't run on FPGA
				int used_fpga = 0;
				uint64_t zs0 = telemetry_now_ns();
				int zret = accel_zstd_batch(accel, cur->z_count, cur->z_srcs, cur->z_lens,
				                            cur->z_dsts, cur->z_caps, cur->z_out_lens, &used_fpga);
				telem_out->zstd_arm_ns += (telemetry_now_ns() - zs0);
				if (finalize_and_commit_slot(cur, zret == 0,
				                             fph, hunkbytes, base_hunk_bytes,
				                             ecc_bytes, header_bytes, comp_cap,
				                             zero_sub_zstd, zero_sub_zstd_len,
				                             &aw, hunk_map, &file_offset, &max_comp_len,
				                             telem_out, errbuf, errlen) != 0) {
					goto fail;
				}
			}
		} else {
			int zret = 0;
			if (cur->z_count > 0) {
				int used_fpga = 0;
				uint64_t z0 = telemetry_now_ns();
				zret = accel_zstd_batch(accel, cur->z_count, cur->z_srcs, cur->z_lens,
				                        cur->z_dsts, cur->z_caps, cur->z_out_lens, &used_fpga);
				uint64_t z1 = telemetry_now_ns();
				if (used_fpga) telem_add_fpga(telem_out, accel, &telem_out->fpga_zstd_ns);
				else           telem_out->zstd_arm_ns += (z1 - z0);
			}
			if (finalize_and_commit_slot(cur, zret == 0,
			                             fph, hunkbytes, base_hunk_bytes,
			                             ecc_bytes, header_bytes, comp_cap,
			                             zero_sub_zstd, zero_sub_zstd_len,
			                             &aw, hunk_map, &file_offset, &max_comp_len,
			                             telem_out, errbuf, errlen) != 0) {
				goto fail;
			}
		}

		h_base += B;
		if (inflight == NULL) {
			uint64_t now = telemetry_now_ns();
			if (progress_cb && (h_base == total_hunks || now - last_cb_ns > 200000000ULL)) {
				progress_cb(cd_drv ? "RIPPING" : "CONVERTING", telem_out->hunks_done, total_hunks, telem_out, progress_userdata);
				last_cb_ns = now;
			}
		}
	}

	// Drain final in-flight FPGA batch before finalizing SHA-1
	if (inflight != NULL) {
		int cret = collect_inflight_slot(accel, inflight, telem_out);
		if (finalize_and_commit_slot(inflight, cret == 0,
		                             fph, hunkbytes, base_hunk_bytes,
		                             ecc_bytes, header_bytes, comp_cap,
		                             zero_sub_zstd, zero_sub_zstd_len,
		                             &aw, hunk_map, &file_offset, &max_comp_len,
		                             telem_out, errbuf, errlen) != 0) {
			goto fail;
		}
		inflight = NULL;
		if (progress_cb) {
			progress_cb(cd_drv ? "RIPPING" : "CONVERTING", total_hunks, total_hunks, telem_out, progress_userdata);
		}
	}

	// Finalize disc rawsha1 (FPGA hardware SHA-1 or ARM SW)
	uint8_t rawsha1[20];
	if (use_hw_sha1) {
		int used_fpga = 0;
		if (accel_sha1_final(accel, rawsha1, &used_fpga) != 0) {
			snprintf(errbuf, errlen, "FPGA SHA-1 finalization failed");
			goto fail;
		}
		telem_add_fpga(telem_out, accel, &telem_out->fpga_sha1_ns);
	} else {
		sha1_final(&disc_sha, rawsha1);
	}

	// 7. Write CHT2 Track Metadata chain
	uint64_t metaoffset = file_offset;
	char     meta_strings[CUE_MAX_TRACKS][160];
	uint32_t meta_lens[CUE_MAX_TRACKS];

	for (int i = 0; i < disc->num_tracks; i++) {
		const cue_track_t *tr = &disc->tracks[i];
		int n = snprintf(meta_strings[i], sizeof(meta_strings[i]),
		                 "TRACK:%d TYPE:%s SUBTYPE:NONE FRAMES:%u PREGAP:%u PGTYPE:%s PGSUB:NONE POSTGAP:%u",
		                 tr->track_num,
		                 cue_track_type_str(tr->type),
		                 tr->frames,
		                 tr->pregap_frames,
		                 cue_track_pgtype_str(tr->type),
		                 tr->postgap_frames);
		if (n < 0 || (size_t)n >= sizeof(meta_strings[i])) {
			snprintf(errbuf, errlen, "CHT2 metadata string overflow on track %d", tr->track_num);
			goto fail;
		}
		meta_lens[i] = (uint32_t)(n + 1); // Include trailing NUL byte (MAME CHT2 convention)
	}

	for (int i = 0; i < disc->num_tracks; i++) {
		uint64_t next_off = (i + 1 < disc->num_tracks) ? (file_offset + 16ULL + meta_lens[i]) : 0ULL;
		uint8_t mhdr[16];
		put_be32(mhdr + 0, CDROM_TRACK_METADATA2_TAG);
		mhdr[4] = CHD_MDFLAGS_CHECKSUM;
		put_be24(mhdr + 5, meta_lens[i]);
		put_be64(mhdr + 8, next_off);
		if (aw_append(&aw, mhdr, 16, &telem_out->disk_write_ns) != 0 ||
		    aw_append(&aw, meta_strings[i], meta_lens[i], &telem_out->disk_write_ns) != 0) {
			snprintf(errbuf, errlen, "Failed writing CHT2 metadata");
			goto fail;
		}
		file_offset += 16ULL + meta_lens[i];
	}

	// Compute overall SHA-1 combining rawsha1 + sorted CHT2 metadata hashes
	uint8_t overall_sha1[20];
	if (compute_overall_sha1(rawsha1, meta_strings, meta_lens, disc->num_tracks, overall_sha1) != 0) {
		snprintf(errbuf, errlen, "Out of memory computing overall SHA-1");
		goto fail;
	}

	// 8. Build & compress CHD v5 Hunk Map
	uint64_t mapoffset = file_offset;
	size_t max_map_hunks = SIZE_MAX / 12U;
	if ((size_t)total_hunks > max_map_hunks) {
		snprintf(errbuf, errlen, "Hunk map size overflow");
		goto fail;
	}
	uint8_t *rawmap = (uint8_t *)malloc((size_t)total_hunks * 12U);
	uint8_t *rle_syms = (uint8_t *)malloc((size_t)total_hunks * 3U + 16U);
	if (!rawmap || !rle_syms) {
		free(rawmap);
		free(rle_syms);
		snprintf(errbuf, errlen, "Out of memory building v5 hunk map");
		goto fail;
	}

	// Build raw 12-byte map entries to calculate exact mapcrc AND collect pass-1 symbols
	uint32_t max_self = 0;
	uint32_t last_self = 0;
	uint8_t *sym_types = (uint8_t *)malloc(total_hunks);
	if (!sym_types) {
		free(rawmap);
		free(rle_syms);
		snprintf(errbuf, errlen, "Out of memory");
		goto fail;
	}

	for (uint32_t h = 0; h < total_hunks; h++) {
		uint8_t *rm = rawmap + (size_t)h * 12U;
		rm[0] = hunk_map[h].type;
		put_be24(rm + 1, hunk_map[h].length);
		put_be48(rm + 4, hunk_map[h].offset);
		put_be16(rm + 10, hunk_map[h].crc16);

		if (hunk_map[h].type == COMP_SELF) {
			uint32_t so = (uint32_t)hunk_map[h].offset;
			if (so == last_self) {
				sym_types[h] = COMP_SELF_0;
			} else if (so == last_self + 1U) {
				sym_types[h] = COMP_SELF_1;
				last_self = so;
			} else {
				sym_types[h] = COMP_SELF;
				last_self = so;
				if (so > max_self) max_self = so;
			}
		} else {
			sym_types[h] = hunk_map[h].type;
		}
	}
	uint16_t mapcrc = calc_crc16(rawmap, (size_t)total_hunks * 12U);
	free(rawmap);

	// RLE-encode sym_types into rle_syms[] (matching libchdr decompress_v5_map)
	size_t rle_count = 0;
	uint32_t hist[16];
	memset(hist, 0, sizeof(hist));

	uint8_t lastcomp = 0;
	for (uint32_t h = 0; h < total_hunks; ) {
		uint8_t cur = sym_types[h];
		if (h > 0 && cur == lastcomp) {
			uint32_t run = 0;
			while (h + run < total_hunks && sym_types[h + run] == lastcomp && run < 2 + 16 + 255) {
				run++;
			}
			// Small RLE encodes repcount = 2 + sym => covers repcount+1 = 3..18 hunks
			// Large RLE encodes repcount = 18 + (hi<<4) + lo => covers repcount+1 = 19..274 hunks
			if (run >= 19) {
				uint32_t rc = run - 1U - 18U; // 0..255
				rle_syms[rle_count++] = COMP_RLE_LARGE;
				rle_syms[rle_count++] = (uint8_t)(rc >> 4);
				rle_syms[rle_count++] = (uint8_t)(rc & 0x0FU);
				hist[COMP_RLE_LARGE]++;
				hist[rc >> 4]++;
				hist[rc & 0x0FU]++;
				h += run;
				continue;
			} else if (run >= 3) {
				uint32_t rc = run - 1U - 2U; // 0..15
				rle_syms[rle_count++] = COMP_RLE_SMALL;
				rle_syms[rle_count++] = (uint8_t)rc;
				hist[COMP_RLE_SMALL]++;
				hist[rc]++;
				h += run;
				continue;
			}
		}
		rle_syms[rle_count++] = cur;
		hist[cur]++;
		lastcomp = cur;
		h++;
	}

	uint8_t  huff_len[16];
	uint16_t huff_code[16];
	build_huff16(hist, huff_len, huff_code);

	uint8_t lengthbits = bits_needed(max_comp_len);
	uint8_t selfbits   = bits_needed(max_self);
	uint8_t parentbits = 1;

	bitwriter_t bw;
	if (bw_init(&bw, (size_t)total_hunks * 4U + 256U) != 0 ||
	    export_huff16_rle(&bw, huff_len) != 0) {
		bw_free(&bw);
		free(rle_syms);
		free(sym_types);
		snprintf(errbuf, errlen, "Failed writing v5 map Huffman tree");
		goto fail;
	}

	// Pass 1: Huffman-coded compression types
	for (size_t i = 0; i < rle_count; i++) {
		uint8_t s = rle_syms[i];
		if (bw_write(&bw, huff_code[s], huff_len[s]) != 0) {
			bw_free(&bw);
			free(rle_syms);
			free(sym_types);
			snprintf(errbuf, errlen, "Failed writing v5 map pass 1");
			goto fail;
		}
	}

	// Pass 2: Fixed-width length/offset/crc16 fields
	int bw_err = 0;
	for (uint32_t h = 0; h < total_hunks && !bw_err; h++) {
		switch (sym_types[h]) {
			case COMP_TYPE_0:
			case COMP_TYPE_1:
			case COMP_TYPE_2:
			case COMP_TYPE_3:
				if (bw_write(&bw, hunk_map[h].length, lengthbits) != 0 ||
				    bw_write(&bw, hunk_map[h].crc16, 16) != 0) {
					bw_err = 1;
				}
				break;
			case COMP_NONE:
				if (bw_write(&bw, hunk_map[h].crc16, 16) != 0) {
					bw_err = 1;
				}
				break;
			case COMP_SELF:
				if (bw_write(&bw, (uint32_t)hunk_map[h].offset, selfbits) != 0) {
					bw_err = 1;
				}
				break;
			default:
				// COMP_SELF_0 / COMP_SELF_1 carry no pass-2 bits
				break;
		}
	}
	if (!bw_err && bw_flush(&bw) != 0) bw_err = 1;
	free(rle_syms);
	free(sym_types);
	if (bw_err) {
		bw_free(&bw);
		snprintf(errbuf, errlen, "Failed writing v5 map pass 2 (out of memory)");
		goto fail;
	}

	uint8_t maphdr[16];
	memset(maphdr, 0, sizeof(maphdr));
	put_be32(maphdr + 0, (uint32_t)bw.len);
	put_be48(maphdr + 4, first_hunk_offset);
	put_be16(maphdr + 10, mapcrc);
	maphdr[12] = lengthbits;
	maphdr[13] = selfbits;
	maphdr[14] = parentbits;
	maphdr[15] = 0;

	if (aw_append(&aw, maphdr, 16, &telem_out->disk_write_ns) != 0 ||
	    aw_append(&aw, bw.buf, bw.len, &telem_out->disk_write_ns) != 0) {
		bw_free(&bw);
		snprintf(errbuf, errlen, "Failed writing v5 hunk map");
		goto fail;
	}
	file_offset += 16ULL + bw.len;
	bw_free(&bw);

	// 9. Rewrite final 124-byte CHD v5 Header at offset 0 & fsync
	memcpy(header_buf + 0, "MComprHD", 8);
	put_be32(header_buf + 8,  CHD_V5_HEADER_LEN);
	put_be32(header_buf + 12, 5U);
	put_be32(header_buf + 16, CHD_CODEC_CD_ZSTD); // slot 0: cdzs
	put_be32(header_buf + 20, (opts->audio_codec == AUDIO_CODEC_FLAC) ? CHD_CODEC_CD_FLAC : 0U); // slot 1: cdfl
	put_be32(header_buf + 24, 0U);
	put_be32(header_buf + 28, 0U);
	put_be64(header_buf + 32, logicalbytes);
	put_be64(header_buf + 40, mapoffset);
	put_be64(header_buf + 48, metaoffset);
	put_be32(header_buf + 56, hunkbytes);
	put_be32(header_buf + 60, CD_FRAME_SIZE);
	memcpy(header_buf + 64, rawsha1, 20);
	memcpy(header_buf + 84, overall_sha1, 20);
	memset(header_buf + 104, 0, 20); // parentsha1 = 0

	if (aw_finish(&aw, header_buf, sizeof(header_buf),
	              &telem_out->disk_write_ns,
	              &telem_out->disk_sync_ns,
	              &telem_out->disk_write_bg_ns) != 0) {
		snprintf(errbuf, errlen, "Failed finalizing CHD header: %s", strerror(errno));
		goto fail;
	}
	telem_out->chd_bytes_out = file_offset;

	telem_out->disk_read_bg_ns = bin_reader_close(&br);

	// Free conversion buffers before read-back verification
	pw_destroy(&pw);
	dedup_free(&dedup);
	if (arm_flac_enc)  FLAC__stream_encoder_delete(arm_flac_enc);
	if (arm_flac_enc2) FLAC__stream_encoder_delete(arm_flac_enc2);
	ZSTD_freeCCtx(sub_cctx);
	free(hunk_map);
	free(pcm_buf);
	free(pcm_buf2);
	free(sub_buf);
	batch_slot_free(&slots[0]);
	batch_slot_free(&slots[1]);

	// 10. Full libchdr read-back verification (overlapped with FPGA HW SHA-1!)
	if (check_cancelled(opts->cancel_cb, opts->cancel_userdata)) {
		unlink(tmp_path);
		fsync_parent_dir(disc->base_dir);
		if (created_rip_dir) rmdir(disc->base_dir);
		return CONVERT_CANCELLED;
	}
	if (opts->verify_after || opts->delete_originals) {
		int vrc = verify_chd_file(tmp_path, rawsha1, overall_sha1, accel, telem_out,
		                          progress_cb, progress_userdata,
		                          opts->cancel_cb, opts->cancel_userdata,
		                          errbuf, errlen);
		if (vrc != 0) {
			unlink(tmp_path);
			fsync_parent_dir(disc->base_dir);
			if (created_rip_dir) rmdir(disc->base_dir);
			return (vrc == 1) ? CONVERT_CANCELLED : CONVERT_ERROR;
		}
	}
	if (check_cancelled(opts->cancel_cb, opts->cancel_userdata)) {
		unlink(tmp_path);
		fsync_parent_dir(disc->base_dir);
		if (created_rip_dir) rmdir(disc->base_dir);
		return CONVERT_CANCELLED;
	}

	// 11. Atomic commit (.chd.tmp.XXXXXXXX -> .chd) + parent dir fsync
	if (!opts->overwrite) {
		// Try atomic non-clobbering link()+unlink() on POSIX filesystems (ext4/tmpfs);
		// fall back to lstat()+rename() on FAT/exFAT where hard links return EPERM/ENOSYS.
		if (link(tmp_path, final_path) == 0) {
			unlink(tmp_path);
		} else if (errno == EEXIST) {
			unlink(tmp_path);
			return CONVERT_SKIPPED_EXISTS;
		} else if (errno == EPERM || errno == ENOSYS || errno == EOPNOTSUPP) {
			if (lstat(final_path, &st) == 0) {
				unlink(tmp_path);
				return CONVERT_SKIPPED_EXISTS;
			}
			if (rename(tmp_path, final_path) != 0) {
				snprintf(errbuf, errlen, "Atomic rename '%s' -> '%s' failed: %s",
				         tmp_path, final_path, strerror(errno));
				unlink(tmp_path);
				return CONVERT_ERROR;
			}
		} else {
			snprintf(errbuf, errlen, "Atomic commit '%s' -> '%s' failed: %s",
			         tmp_path, final_path, strerror(errno));
			unlink(tmp_path);
			return CONVERT_ERROR;
		}
	} else {
		if (rename(tmp_path, final_path) != 0) {
			snprintf(errbuf, errlen, "Atomic rename '%s' -> '%s' failed: %s",
			         tmp_path, final_path, strerror(errno));
			unlink(tmp_path);
			return CONVERT_ERROR;
		}
	}
	fsync_parent_dir(disc->base_dir);

	// 12. Safe original deletion (ONLY after verified atomic commit, never for optical drive!)
	if (opts->delete_originals && cd_drv == NULL) {
		delete_disc_originals(disc);
	}

	telem_out->end_ns = telemetry_now_ns();
	return CONVERT_OK;

fail:
	if (inflight != NULL && accel) {
		collect_inflight_slot(accel, inflight, telem_out);
	}
	pw_destroy(&pw);
	aw_abort(&aw);
	if (tmp_path[0]) {
		unlink(tmp_path);
		fsync_parent_dir(disc->base_dir);
	}
	if (created_rip_dir) {
		rmdir(disc->base_dir);
	}
	bin_reader_close(&br);
	dedup_free(&dedup);
	if (arm_flac_enc)  FLAC__stream_encoder_delete(arm_flac_enc);
	if (arm_flac_enc2) FLAC__stream_encoder_delete(arm_flac_enc2);
	if (sub_cctx) ZSTD_freeCCtx(sub_cctx);
	free(hunk_map);
	free(pcm_buf);
	free(pcm_buf2);
	free(sub_buf);
	batch_slot_free(&slots[0]);
	batch_slot_free(&slots[1]);
	return cancelled ? CONVERT_CANCELLED : CONVERT_ERROR;
}

chd_convert_result_t chd_convert_disc(const cue_disc_t *disc,
                                      const chd_convert_opts_t *opts,
                                      accel_backend_t *accel,
                                      chd_telemetry_t *telem_out,
                                      chd_progress_cb progress_cb,
                                      void *progress_userdata,
                                      char *out_chd_path, size_t out_chd_path_sz,
                                      char *errbuf, size_t errlen) {
	return chd_convert_disc_internal(disc, NULL, opts, accel, telem_out,
	                                 progress_cb, progress_userdata,
	                                 out_chd_path, out_chd_path_sz, errbuf, errlen);
}

chd_convert_result_t chd_rip_disc(cd_drive_t *drv,
                                  const cue_disc_t *disc,
                                  const chd_convert_opts_t *opts,
                                  accel_backend_t *accel,
                                  chd_telemetry_t *telem_out,
                                  chd_progress_cb progress_cb,
                                  void *progress_userdata,
                                  char *out_chd_path, size_t out_chd_path_sz,
                                  char *errbuf, size_t errlen) {
	return chd_convert_disc_internal(disc, drv, opts, accel, telem_out,
	                                 progress_cb, progress_userdata,
	                                 out_chd_path, out_chd_path_sz, errbuf, errlen);
}
