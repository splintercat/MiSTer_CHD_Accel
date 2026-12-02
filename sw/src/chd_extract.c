#define _GNU_SOURCE
#include "chd_extract.h"

#include <ctype.h>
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

#include "libchdr/cdrom.h"
#include "libchdr/chd.h"
#include "sha1.h"
#include "zstd.h"

// ============================================================================
// Constants & Little/Big Endian Helpers
// ============================================================================

#define EXTRACT_MAX_HUNKBYTES    (1024U * 1024U)
#define EXTRACT_MAX_TOTAL_FRAMES 1000000U          // ~2.3 GB CD/GD-ROM upper bound (prevents 32-bit wrap)
#define EXTRACT_RA_SIZE          (4U * 1024U * 1024U) // 2 x 4 MiB = 8 MiB async double-buffered CHD reader
#define EXTRACT_MACRO_HUNKS      16U                  // 16 hunks/batch (~313 KiB) for dual-core work-stealing
#define EXTRACT_AW_BUF_SIZE      (8U * 1024U * 1024U) // 2 x 8 MiB = 16 MiB async output writer
#define EXTRACT_MAX_DEPTH        32

static const uint8_t s_cd_sync[12] = {
	0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
};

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

static uint16_t s_crc16_tbl[256];
static int      s_crc16_ready = 0;

static void init_crc16_tbl(void) {
	if (s_crc16_ready) return;
	for (uint32_t i = 0; i < 256U; i++) {
		uint16_t c = (uint16_t)(i << 8);
		for (int b = 0; b < 8; b++) {
			c = (c & 0x8000U) ? (uint16_t)((c << 1) ^ 0x1021U) : (uint16_t)(c << 1);
		}
		s_crc16_tbl[i] = c;
	}
	s_crc16_ready = 1;
}

static uint16_t calc_crc16_sw(const uint8_t *data, size_t len) {
	uint16_t crc = 0xFFFFU;
	for (size_t i = 0; i < len; i++) {
		crc = (uint16_t)((crc << 8) ^ s_crc16_tbl[((crc >> 8) ^ data[i]) & 0xFFU]);
	}
	return crc;
}

static inline uint16_t get_be16(const uint8_t *p) {
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t get_be24(const uint8_t *p) {
	return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}

static inline uint32_t get_be32(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint64_t get_be48(const uint8_t *p) {
	return ((uint64_t)p[0] << 40) | ((uint64_t)p[1] << 32) |
	       ((uint64_t)p[2] << 24) | ((uint64_t)p[3] << 16) |
	       ((uint64_t)p[4] << 8)  | (uint64_t)p[5];
}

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

static inline void write_le16(uint8_t *p, uint16_t v) {
	memcpy(p, &v, sizeof(v));
}

static inline void write_le32(uint8_t *p, uint32_t v) {
	memcpy(p, &v, sizeof(v));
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

// ============================================================================
// Public NEON / SWAR ECC Generator & CDDA Byte-Swapper
// ============================================================================

const char *chd_extract_fmt_name(chd_extract_fmt_t fmt) {
	switch (fmt) {
		case EXTRACT_FMT_CUE_SINGLE: return "BIN+CUE (single)";
		case EXTRACT_FMT_CUE_SPLIT:  return "BIN+CUE (split)";
		case EXTRACT_FMT_ISO:        return "ISO (2048B/auto)";
		default:                     return "BIN+CUE";
	}
}

void chd_byteswap_cdda_sector(uint8_t *dst, const uint8_t *src) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
	for (uint32_t b = 0; b < 2352U; b += 16U) {
		vst1q_u8(dst + b, vrev16q_u8(vld1q_u8(src + b)));
	}
#else
	for (uint32_t b = 0; b < 2352U; b += 2U) {
		dst[b]     = src[b + 1];
		dst[b + 1] = src[b];
	}
#endif
}

void chd_ecc_generate_fast(uint8_t *sector) {
	uint8_t       *data  = sector + 12;
	const int      mode2 = (sector[15] == 2);

	// 1. P-parity (86 x 2 bytes at sector[2076..2247])
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
	static const uint8_t mask_lo4_arr[16] = {
		0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
		0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
	};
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
		uint8_t *p0_out = sector + 2076 + row;
		uint8_t *p1_out = sector + 2076 + 86 + row;
		for (int k = 0; k < 16; k++) {
			uint8_t p0 = s_ecchigh[idx[k]];
			p0_out[k] = p0;
			p1_out[k] = (uint8_t)(v2a[k] ^ p0);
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
		write_le32(sector + 2076 + 80,      p0);
		write_le32(sector + 2076 + 86 + 80, v2 ^ p0);
	}
#else
	for (int row = 0; row <= 80; row += 4) {
		uint32_t v1 = 0, v2 = 0;
		const uint8_t *q = data + row;
		if (mode2 && row == 0) {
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
		write_le32(sector + 2076 + row,      p0);
		write_le32(sector + 2076 + 86 + row, v2 ^ p0);
	}
#endif
	// Tail P rows 84..85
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
		write_le16(sector + 2076 + 84,      p0);
		write_le16(sector + 2076 + 86 + 84, (uint16_t)((v2 & 0xFFFFU) ^ p0));
	}

	// 2. Q-parity (52 x 2 bytes at sector[2248..2351], reads P-parity written above!)
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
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
		uint8_t *q0_out = sector + 2248 + p * 2;
		uint8_t *q1_out = sector + 2248 + 52 + p * 2;
		for (int k = 0; k < 8; k++) {
			uint8_t q0 = s_ecchigh[idx[k]];
			q0_out[k] = q0;
			q1_out[k] = (uint8_t)(v2a[k] ^ q0);
		}
	}
	const int q_tail_start = 24;
#else
	const int q_tail_start = 0;
#endif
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
		write_le32(sector + 2248 + p * 2,      q0);
		write_le32(sector + 2248 + 52 + p * 2, v2 ^ q0);
	}
}

// ============================================================================
// Secure .chd Directory Scanner (mirrors cue_scan_dir)
// ============================================================================

static int ends_with_ci(const char *s, const char *suffix) {
	size_t sl = strlen(s), su = strlen(suffix);
	if (sl < su) return 0;
	return strcasecmp(s + (sl - su), suffix) == 0;
}

static int safe_join_path(const char *dir, const char *name, char *out, size_t out_sz) {
	int n;
	size_t dl = strlen(dir);
	if (dl > 0 && dir[dl - 1] == '/') {
		n = snprintf(out, out_sz, "%s%s", dir, name);
	} else {
		n = snprintf(out, out_sz, "%s/%s", dir, name);
	}
	return (n < 0 || (size_t)n >= out_sz) ? -1 : 0;
}

static int list_push(cue_list_t *list, const char *path) {
	if (list->count == list->cap) {
		size_t ncap = (list->cap == 0) ? 32U : list->cap * 2U;
		char **np = (char **)realloc(list->paths, ncap * sizeof(char *));
		if (!np) return -1;
		list->paths = np;
		list->cap   = ncap;
	}
	list->paths[list->count] = strdup(path);
	if (!list->paths[list->count]) return -1;
	list->count++;
	return 0;
}

static int cmp_strptr(const void *a, const void *b) {
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int scan_chd_walk(const char *dir_path, int recursive, int depth, cue_list_t *list) {
	if (depth > EXTRACT_MAX_DEPTH) return 0;
	DIR *d = opendir(dir_path);
	if (!d) return -1;

	struct dirent *ent;
	char child[CUE_PATH_MAX];
	int rc = 0;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
		if (ent->d_name[0] == '.') continue;
		if (safe_join_path(dir_path, ent->d_name, child, sizeof(child)) != 0) continue;

		struct stat st;
		if (lstat(child, &st) != 0) continue; // never follow symlinks
		if (S_ISDIR(st.st_mode)) {
			if (recursive) {
				scan_chd_walk(child, recursive, depth + 1, list);
			}
		} else if (S_ISREG(st.st_mode)) {
			if (ends_with_ci(ent->d_name, ".chd")) {
				if (list_push(list, child) != 0) {
					rc = -1;
					break;
				}
			}
		}
	}
	closedir(d);
	return rc;
}

int chd_scan_dir(const char *root_dir, int recursive, cue_list_t *list) {
	memset(list, 0, sizeof(*list));
	if (!root_dir || !*root_dir) return -1;

	struct stat st;
	if (lstat(root_dir, &st) != 0) return -1;
	if (S_ISREG(st.st_mode)) {
		if (ends_with_ci(root_dir, ".chd")) {
			return list_push(list, root_dir);
		}
		return -1;
	}
	if (!S_ISDIR(st.st_mode) && stat(root_dir, &st) != 0) return -1;
	if (!S_ISDIR(st.st_mode)) return -1;

	char clean[CUE_PATH_MAX];
	int cn = snprintf(clean, sizeof(clean), "%s", root_dir);
	if (cn < 0 || (size_t)cn >= sizeof(clean)) return -1;
	size_t l = strlen(clean);
	while (l > 1 && clean[l - 1] == '/') clean[--l] = '\0';

	if (scan_chd_walk(clean, recursive, 0, list) != 0) {
		cue_list_free(list);
		return -1;
	}
	if (list->count > 1) {
		qsort(list->paths, list->count, sizeof(char *), cmp_strptr);
	}
	return 0;
}

// ============================================================================
// Dual-Core Fast CHD Hunk Reader (v5 Direct cdzs+NEON + Universal libchdr)
// ============================================================================

typedef struct {
	chd_file  *chd;
	ZSTD_DCtx *dctx;
	uint8_t   *base_scratch;
	uint8_t   *sub_scratch;
	uint32_t   hunkbytes;
	uint32_t   frames;
} dec_core_ctx_t;

typedef struct {
	chd_file          *chd[2];
	const chd_header  *hdr;
	int                fast_v5;
	int                raw_fd;
	uint64_t           file_size;

	// Double-buffered 2 x 4 MiB async sequential CHD reader (overlaps USB/SD I/O with decode)
	pthread_mutex_t    ra_mu;
	pthread_cond_t     ra_cv_req;
	pthread_cond_t     ra_cv_rdy;
	pthread_t          ra_tid;
	int                ra_started;
	int                ra_stop;
	uint8_t           *ra_slot[2];
	uint64_t           ra_slot_off[2];
	size_t             ra_slot_len[2];
	int                ra_slot_state[2]; // 0=NEED_FILL, 1=FILLING, 2=READY, 3=ERR
	int                ra_cur;           // Active READY slot (0 or 1)
	int                ra_cur_valid;     // 1 once Core 0 owns ra_slot[ra_cur] in READY state
	uint64_t           ra_cur_off;       // Lock-free mirror of ra_slot_off[ra_cur]
	size_t             ra_cur_len;       // Lock-free mirror of ra_slot_len[ra_cur]

	uint8_t           *comp_slots[EXTRACT_MACRO_HUNKS];
	size_t             comp_cap;

	dec_core_ctx_t     core[2];

	// Worker thread for Core 1 parallel work-stealing decompression
	pthread_mutex_t    mu;
	pthread_cond_t     cv_work;
	pthread_cond_t     cv_done;
	pthread_t          tid;
	int                worker_started;
	int                work_ready;
	int                stop;

	// Current macro-batch dispatch state (shared via atomic job_next_bi)
	uint32_t           job_h_base;
	uint32_t           job_B;
	uint32_t           job_next_bi;
	int                job_abort;
	int                job_verify_crc_sw;
	uint8_t           *job_dst_base;
	int                job_fast[EXTRACT_MACRO_HUNKS];
	uint32_t           job_complen[EXTRACT_MACRO_HUNKS];
	uint16_t           job_crc16[EXTRACT_MACRO_HUNKS];
	int                job_err;
	uint32_t           job_err_hunk;
	char               job_err_msg[128];
	int                batch_active;

	uint64_t           disk_read_ns;
	uint64_t           disk_read_bg_ns;
	uint64_t           arm_decode_ns;
} fast_chd_t;

static int pread_full(int fd, uint8_t *buf, size_t len, uint64_t off) {
	size_t got = 0;
	while (got < len) {
		ssize_t r = pread(fd, buf + got, len - got, (off_t)(off + got));
		if (r < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (r == 0) return -1;
		got += (size_t)r;
	}
	return 0;
}

static void *fast_ra_thread_main(void *arg) {
	fast_chd_t *fc = (fast_chd_t *)arg;
	pthread_mutex_lock(&fc->ra_mu);
	for (;;) {
		if (fc->ra_stop) break;
		int pick = -1;
		if (fc->ra_slot_state[fc->ra_cur] == 0) {
			pick = fc->ra_cur;
		} else if (fc->ra_slot_state[fc->ra_cur ^ 1] == 0) {
			pick = fc->ra_cur ^ 1;
		} else {
			pthread_cond_wait(&fc->ra_cv_req, &fc->ra_mu);
			continue;
		}

		uint64_t off = fc->ra_slot_off[pick];
		uint8_t *buf = fc->ra_slot[pick];
		fc->ra_slot_state[pick] = 1; // FILLING
		pthread_mutex_unlock(&fc->ra_mu);

		uint64_t avail = (off < fc->file_size) ? (fc->file_size - off) : 0ULL;
		if (avail > (uint64_t)EXTRACT_RA_SIZE) avail = (uint64_t)EXTRACT_RA_SIZE;

		uint64_t rt0 = telemetry_now_ns();
		int rc = 0;
		if (avail > 0) {
			rc = pread_full(fc->raw_fd, buf, (size_t)avail, off);
		}
		uint64_t dt = telemetry_now_ns() - rt0;

		pthread_mutex_lock(&fc->ra_mu);
		fc->disk_read_bg_ns += dt;
		if (rc == 0) {
			fc->ra_slot_len[pick]   = (size_t)avail;
			fc->ra_slot_state[pick] = 2; // READY
		} else {
			fc->ra_slot_len[pick]   = 0;
			fc->ra_slot_state[pick] = 3; // ERR
		}
		pthread_cond_broadcast(&fc->ra_cv_rdy);
	}
	pthread_mutex_unlock(&fc->ra_mu);
	return NULL;
}

static int fast_chd_read_comp(fast_chd_t *fc, uint64_t off, uint32_t len, uint8_t *dst) {
	if (len == 0 || len > fc->comp_cap || off > fc->file_size || len > fc->file_size - off) {
		return -1;
	}

	// 99.9% lock-free fast path: completely inside currently owned READY slot
	if (fc->ra_cur_valid &&
	    off >= fc->ra_cur_off &&
	    (off - fc->ra_cur_off) + (uint64_t)len <= (uint64_t)fc->ra_cur_len) {
		memcpy(dst, fc->ra_slot[fc->ra_cur] + (off - fc->ra_cur_off), len);
		return 0;
	}

	if (!fc->ra_started) {
		uint64_t rt0 = telemetry_now_ns();
		int rc = pread_full(fc->raw_fd, dst, len, off);
		fc->disk_read_ns += telemetry_now_ns() - rt0;
		return rc;
	}

	// Rare backward seek: serve directly via pread without disturbing sequential prefetch
	if (fc->ra_cur_valid && off < fc->ra_cur_off) {
		uint64_t rt0 = telemetry_now_ns();
		int rc = pread_full(fc->raw_fd, dst, len, off);
		fc->disk_read_ns += telemetry_now_ns() - rt0;
		return rc;
	}

	uint64_t wt0 = telemetry_now_ns();
	pthread_mutex_lock(&fc->ra_mu);

	// First call: wait for initial active slot 0 to become READY
	if (!fc->ra_cur_valid) {
		int c = fc->ra_cur;
		while (fc->ra_slot_state[c] == 0 || fc->ra_slot_state[c] == 1) {
			pthread_cond_wait(&fc->ra_cv_rdy, &fc->ra_mu);
		}
		if (fc->ra_slot_state[c] == 2) {
			fc->ra_cur_off   = fc->ra_slot_off[c];
			fc->ra_cur_len   = fc->ra_slot_len[c];
			fc->ra_cur_valid = 1;
			if (off >= fc->ra_cur_off &&
			    (off - fc->ra_cur_off) + (uint64_t)len <= (uint64_t)fc->ra_cur_len) {
				memcpy(dst, fc->ra_slot[c] + (off - fc->ra_cur_off), len);
				pthread_mutex_unlock(&fc->ra_mu);
				fc->disk_read_ns += telemetry_now_ns() - wt0;
				return 0;
			}
		} else {
			pthread_mutex_unlock(&fc->ra_mu);
			fc->disk_read_ns += telemetry_now_ns() - wt0;
			return -1;
		}
	}

	// Sequential wrap into next slot (either spanning boundary or starting inside next slot)
	int cur  = fc->ra_cur;
	int next = cur ^ 1;
	while (fc->ra_slot_state[next] == 0 || fc->ra_slot_state[next] == 1) {
		pthread_cond_wait(&fc->ra_cv_rdy, &fc->ra_mu);
	}
	if (fc->ra_slot_state[next] == 2) {
		uint64_t cur_end  = fc->ra_cur_off + (uint64_t)fc->ra_cur_len;
		uint64_t next_off = fc->ra_slot_off[next];
		uint64_t next_end = next_off + (uint64_t)fc->ra_slot_len[next];

		// Case 1: spans end of cur into start of next
		if (off < cur_end && next_off == cur_end && off + (uint64_t)len <= next_end) {
			size_t first = (size_t)(cur_end - off);
			size_t rest  = (size_t)len - first;
			memcpy(dst, fc->ra_slot[cur] + (off - fc->ra_cur_off), first);
			memcpy(dst + first, fc->ra_slot[next], rest);

			fc->ra_cur            = next;
			fc->ra_cur_off        = next_off;
			fc->ra_cur_len        = fc->ra_slot_len[next];
			fc->ra_slot_off[cur]  = next_off + (uint64_t)EXTRACT_RA_SIZE;
			fc->ra_slot_len[cur]  = 0;
			fc->ra_slot_state[cur]= 0;
			pthread_cond_signal(&fc->ra_cv_req);
			pthread_mutex_unlock(&fc->ra_mu);
			fc->disk_read_ns += telemetry_now_ns() - wt0;
			return 0;
		}

		// Case 2: starts completely inside next slot (e.g., skipped small non-cdzs gap)
		if (off >= next_off && (off - next_off) + (uint64_t)len <= (uint64_t)fc->ra_slot_len[next]) {
			memcpy(dst, fc->ra_slot[next] + (off - next_off), len);

			fc->ra_cur            = next;
			fc->ra_cur_off        = next_off;
			fc->ra_cur_len        = fc->ra_slot_len[next];
			fc->ra_slot_off[cur]  = next_off + (uint64_t)EXTRACT_RA_SIZE;
			fc->ra_slot_len[cur]  = 0;
			fc->ra_slot_state[cur]= 0;
			pthread_cond_signal(&fc->ra_cv_req);
			pthread_mutex_unlock(&fc->ra_mu);
			fc->disk_read_ns += telemetry_now_ns() - wt0;
			return 0;
		}
	}

	// Case 3: Large forward jump (> 4 MiB, e.g. past a big cdfl audio section): re-sync both slots
	while (fc->ra_slot_state[0] == 1 || fc->ra_slot_state[1] == 1) {
		pthread_cond_wait(&fc->ra_cv_rdy, &fc->ra_mu);
	}
	fc->ra_cur          = 0;
	fc->ra_cur_valid    = 0;
	fc->ra_slot_off[0]  = off;
	fc->ra_slot_len[0]  = 0;
	fc->ra_slot_state[0]= 0;
	fc->ra_slot_off[1]  = off + (uint64_t)EXTRACT_RA_SIZE;
	fc->ra_slot_len[1]  = 0;
	fc->ra_slot_state[1]= 0;
	pthread_cond_signal(&fc->ra_cv_req);

	while (fc->ra_slot_state[0] == 0 || fc->ra_slot_state[0] == 1) {
		pthread_cond_wait(&fc->ra_cv_rdy, &fc->ra_mu);
	}
	int ok = 0;
	if (fc->ra_slot_state[0] == 2 && (size_t)len <= fc->ra_slot_len[0]) {
		fc->ra_cur_off   = fc->ra_slot_off[0];
		fc->ra_cur_len   = fc->ra_slot_len[0];
		fc->ra_cur_valid = 1;
		memcpy(dst, fc->ra_slot[0], len);
		ok = 1;
	}
	pthread_mutex_unlock(&fc->ra_mu);
	fc->disk_read_ns += telemetry_now_ns() - wt0;
	return ok ? 0 : -1;
}

static int decode_cdzs_fast(dec_core_ctx_t *ctx,
                            const uint8_t *src, uint32_t complen,
                            uint16_t exp_crc16, int verify_crc_sw,
                            uint8_t *dest, char *emsg, size_t elen) {
	const uint32_t frames        = ctx->frames;
	const uint32_t ecc_bytes     = (frames + 7U) / 8U;
	const uint32_t complen_bytes = (ctx->hunkbytes < 65536U) ? 2U : 3U;
	const uint32_t header_bytes  = ecc_bytes + complen_bytes;

	if (complen < header_bytes) {
		snprintf(emsg, elen, "cdzs hunk truncated");
		return -1;
	}
	uint32_t complen_base = ((uint32_t)src[ecc_bytes] << 8) | src[ecc_bytes + 1];
	if (complen_bytes > 2U) {
		complen_base = (complen_base << 8) | src[ecc_bytes + 2];
	}
	if (complen_base > complen - header_bytes) {
		snprintf(emsg, elen, "cdzs base length out of bounds");
		return -1;
	}

	const size_t base_out = (size_t)frames * CD_MAX_SECTOR_DATA;
	const size_t sub_out  = (size_t)frames * CD_MAX_SUBCODE_DATA;
	size_t zret = ZSTD_decompressDCtx(ctx->dctx, ctx->base_scratch, base_out,
	                                  src + header_bytes, complen_base);
	if (ZSTD_isError(zret) || zret != base_out) {
		snprintf(emsg, elen, "cdzs base zstd decode failed (%s)",
		         ZSTD_isError(zret) ? ZSTD_getErrorName(zret) : "short output");
		return -1;
	}

	uint32_t sub_comp_len = complen - header_bytes - complen_base;
	if (sub_comp_len > 0) {
		size_t sret = ZSTD_decompressDCtx(ctx->dctx, ctx->sub_scratch, sub_out,
		                                  src + header_bytes + complen_base, sub_comp_len);
		if (ZSTD_isError(sret) || sret != sub_out) {
			snprintf(emsg, elen, "cdzs subcode zstd decode failed");
			return -1;
		}
		for (uint32_t f = 0; f < frames; f++) {
			uint8_t *sec = dest + (size_t)f * CD_FRAME_SIZE;
			memcpy(sec, ctx->base_scratch + (size_t)f * CD_MAX_SECTOR_DATA, CD_MAX_SECTOR_DATA);
			memcpy(sec + CD_MAX_SECTOR_DATA,
			       ctx->sub_scratch + (size_t)f * CD_MAX_SUBCODE_DATA,
			       CD_MAX_SUBCODE_DATA);
			if ((src[f >> 3] & (1U << (f & 7U))) != 0U) {
				memcpy(sec, s_cd_sync, 12);
				chd_ecc_generate_fast(sec);
			}
		}
	} else {
		// Fast path (99.9%+ of hunks): zero subcodes directly in dest without sub_scratch bounce
		for (uint32_t f = 0; f < frames; f++) {
			uint8_t *sec = dest + (size_t)f * CD_FRAME_SIZE;
			memcpy(sec, ctx->base_scratch + (size_t)f * CD_MAX_SECTOR_DATA, CD_MAX_SECTOR_DATA);
			memset(sec + CD_MAX_SECTOR_DATA, 0, CD_MAX_SUBCODE_DATA);
			if ((src[f >> 3] & (1U << (f & 7U))) != 0U) {
				memcpy(sec, s_cd_sync, 12);
				chd_ecc_generate_fast(sec);
			}
		}
	}

	if (verify_crc_sw) {
		if (calc_crc16_sw(dest, ctx->hunkbytes) != exp_crc16) {
			snprintf(emsg, elen, "cdzs block CRC-16 mismatch");
			return -1;
		}
	}
	return 0;
}

static int decode_steal_loop(fast_chd_t *fc, int core_id,
                             uint32_t h_base, uint32_t B,
                             int verify_crc_sw, uint8_t *dst_base,
                             uint32_t *err_hunk_out, char *emsg, size_t elen) {
	dec_core_ctx_t *ctx = &fc->core[core_id];
	for (;;) {
		if (__atomic_load_n(&fc->job_abort, __ATOMIC_RELAXED)) {
			return 0;
		}
		uint32_t bi = __atomic_fetch_add(&fc->job_next_bi, 1U, __ATOMIC_RELAXED);
		if (bi >= B) break;

		uint32_t h   = h_base + bi;
		uint8_t *dst = dst_base + (size_t)bi * fc->hdr->hunkbytes;
		if (fc->job_fast[bi]) {
			if (decode_cdzs_fast(ctx, fc->comp_slots[bi], fc->job_complen[bi],
			                     fc->job_crc16[bi], verify_crc_sw, dst, emsg, elen) != 0) {
				*err_hunk_out = h;
				__atomic_store_n(&fc->job_abort, 1, __ATOMIC_RELAXED);
				return -1;
			}
		} else {
			chd_error cerr = chd_read(ctx->chd, h, dst);
			if (cerr != CHDERR_NONE) {
				snprintf(emsg, elen, "%s", chd_error_string(cerr));
				*err_hunk_out = h;
				__atomic_store_n(&fc->job_abort, 1, __ATOMIC_RELAXED);
				return -1;
			}
		}
	}
	return 0;
}

static void *fast_chd_worker_main(void *arg) {
	fast_chd_t *fc = (fast_chd_t *)arg;
	pthread_mutex_lock(&fc->mu);
	for (;;) {
		while (!fc->work_ready && !fc->stop) {
			pthread_cond_wait(&fc->cv_work, &fc->mu);
		}
		if (!fc->work_ready && fc->stop) break;

		uint32_t h_base   = fc->job_h_base;
		uint32_t B        = fc->job_B;
		int      vcrc     = fc->job_verify_crc_sw;
		uint8_t *dst_base = fc->job_dst_base;
		pthread_mutex_unlock(&fc->mu);

		uint32_t eh = 0;
		char emsg[128] = {0};
		int rc = decode_steal_loop(fc, 1, h_base, B, vcrc, dst_base, &eh, emsg, sizeof(emsg));

		pthread_mutex_lock(&fc->mu);
		fc->job_err      = rc;
		fc->job_err_hunk = eh;
		snprintf(fc->job_err_msg, sizeof(fc->job_err_msg), "%s", emsg);
		fc->work_ready = 0;
		pthread_cond_signal(&fc->cv_done);
	}
	pthread_mutex_unlock(&fc->mu);
	return NULL;
}

static uint64_t fast_chd_get_bg_read_ns(fast_chd_t *fc) {
	if (!fc->ra_started) return fc->disk_read_bg_ns;
	pthread_mutex_lock(&fc->ra_mu);
	uint64_t v = fc->disk_read_bg_ns;
	pthread_mutex_unlock(&fc->ra_mu);
	return v;
}

static void fast_chd_decode_abort(fast_chd_t *fc) {
	if (!fc || !fc->batch_active) return;
	__atomic_store_n(&fc->job_abort, 1, __ATOMIC_RELAXED);
	if (fc->worker_started) {
		pthread_mutex_lock(&fc->mu);
		while (fc->work_ready) {
			pthread_cond_wait(&fc->cv_done, &fc->mu);
		}
		pthread_mutex_unlock(&fc->mu);
	}
	fc->batch_active = 0;
}

static void fast_chd_close(fast_chd_t *fc) {
	if (!fc) return;
	fast_chd_decode_abort(fc);
	if (fc->worker_started) {
		pthread_mutex_lock(&fc->mu);
		fc->stop = 1;
		pthread_cond_signal(&fc->cv_work);
		pthread_mutex_unlock(&fc->mu);
		pthread_join(fc->tid, NULL);
		pthread_cond_destroy(&fc->cv_done);
		pthread_cond_destroy(&fc->cv_work);
		pthread_mutex_destroy(&fc->mu);
		fc->worker_started = 0;
	}
	if (fc->ra_started) {
		pthread_mutex_lock(&fc->ra_mu);
		fc->ra_stop = 1;
		pthread_cond_broadcast(&fc->ra_cv_req);
		pthread_mutex_unlock(&fc->ra_mu);
		pthread_join(fc->ra_tid, NULL);
		pthread_cond_destroy(&fc->ra_cv_rdy);
		pthread_cond_destroy(&fc->ra_cv_req);
		pthread_mutex_destroy(&fc->ra_mu);
		fc->ra_started = 0;
	}
	for (int i = 0; i < 2; i++) {
		if (fc->core[i].dctx) ZSTD_freeDCtx(fc->core[i].dctx);
		free(fc->core[i].base_scratch);
		free(fc->core[i].sub_scratch);
		if (fc->chd[i]) chd_close(fc->chd[i]);
		free(fc->ra_slot[i]);
	}
	for (uint32_t k = 0; k < EXTRACT_MACRO_HUNKS; k++) {
		free(fc->comp_slots[k]);
	}
	if (fc->raw_fd >= 0) close(fc->raw_fd);
	memset(fc, 0, sizeof(*fc));
	fc->raw_fd = -1;
}

static int fast_chd_open(fast_chd_t *fc, const char *chd_path, char *errbuf, size_t errlen) {
	memset(fc, 0, sizeof(*fc));
	fc->raw_fd = -1;
	init_crc16_tbl();

	// Reject symlinks & non-regular files before opening
	struct stat st;
	if (lstat(chd_path, &st) != 0) {
		snprintf(errbuf, errlen, "Cannot stat '%s': %s", chd_path, strerror(errno));
		return -1;
	}
	if (!S_ISREG(st.st_mode)) {
		snprintf(errbuf, errlen, "Refusing non-regular file '%s'", chd_path);
		return -1;
	}
	fc->file_size = (uint64_t)st.st_size;

	chd_error err = chd_open(chd_path, CHD_OPEN_READ, NULL, &fc->chd[0]);
	if (err != CHDERR_NONE) {
		snprintf(errbuf, errlen, "chd_open failed: %s", chd_error_string(err));
		return -1;
	}
	fc->hdr = chd_get_header(fc->chd[0]);
	if (!fc->hdr || fc->hdr->hunkcount == 0 || fc->hdr->hunkbytes == 0 ||
	    fc->hdr->logicalbytes == 0 || fc->hdr->hunkbytes > EXTRACT_MAX_HUNKBYTES) {
		snprintf(errbuf, errlen, "Invalid CHD geometry (hunkbytes=%u)",
		         fc->hdr ? fc->hdr->hunkbytes : 0U);
		fast_chd_close(fc);
		return -1;
	}
	uint64_t max_logical = (uint64_t)fc->hdr->hunkcount * (uint64_t)fc->hdr->hunkbytes;
	uint64_t min_logical = (uint64_t)(fc->hdr->hunkcount - 1U) * (uint64_t)fc->hdr->hunkbytes;
	if (fc->hdr->logicalbytes > max_logical || fc->hdr->logicalbytes <= min_logical) {
		snprintf(errbuf, errlen, "Inconsistent CHD logicalbytes vs hunk geometry");
		fast_chd_close(fc);
		return -1;
	}

	// Give libchdr a 2 MiB read-ahead cache on Core 0 for fast universal codec fallback
	chd_set_cache_budget(fc->chd[0], 2U * 1024U * 1024U);

	// Open second independent handle for Core 1 parallel decode (non-fatal if OOM)
	if (chd_open(chd_path, CHD_OPEN_READ, NULL, &fc->chd[1]) == CHDERR_NONE) {
		chd_set_cache_budget(fc->chd[1], 1U * 1024U * 1024U);
	}

	// Enable direct v5 cdzs + NEON ECC fast-path with double-buffered async reader
	if (fc->hdr->version == 5 &&
	    fc->hdr->rawmap != NULL &&
	    fc->hdr->mapentrybytes == 12 &&
	    fc->hdr->hunkbytes <= 65536U &&
	    (fc->hdr->hunkbytes % CD_FRAME_SIZE) == 0) {
		int has_cdzs = 0;
		for (int i = 0; i < 4; i++) {
			if (fc->hdr->compression[i] == CHD_CODEC_CD_ZSTD) has_cdzs = 1;
		}
		if (has_cdzs) {
			int rfd = open(chd_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
			if (rfd >= 0) {
				struct stat rst;
				if (fstat(rfd, &rst) != 0 || !S_ISREG(rst.st_mode)) {
					close(rfd);
					rfd = -1;
				} else {
					fc->file_size = (uint64_t)rst.st_size;
				}
			}
			if (rfd >= 0) {
#if defined(POSIX_FADV_SEQUENTIAL)
				(void)posix_fadvise(rfd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
				uint8_t *ra0 = (uint8_t *)malloc(EXTRACT_RA_SIZE);
				uint8_t *ra1 = (uint8_t *)malloc(EXTRACT_RA_SIZE);
				uint32_t frames = fc->hdr->hunkbytes / CD_FRAME_SIZE;
				int ok = (ra0 != NULL && ra1 != NULL);
				fc->comp_cap = fc->hdr->hunkbytes;
				for (uint32_t k = 0; k < EXTRACT_MACRO_HUNKS && ok; k++) {
					fc->comp_slots[k] = (uint8_t *)malloc(fc->comp_cap);
					if (!fc->comp_slots[k]) ok = 0;
				}
				for (int c = 0; c < 2 && ok; c++) {
					fc->core[c].hunkbytes    = fc->hdr->hunkbytes;
					fc->core[c].frames       = frames;
					fc->core[c].dctx         = ZSTD_createDCtx();
					fc->core[c].base_scratch = (uint8_t *)malloc((size_t)frames * CD_MAX_SECTOR_DATA);
					fc->core[c].sub_scratch  = (uint8_t *)malloc((size_t)frames * CD_MAX_SUBCODE_DATA);
					if (!fc->core[c].dctx || !fc->core[c].base_scratch || !fc->core[c].sub_scratch) {
						ok = 0;
					}
				}
				if (ok) {
					fc->raw_fd     = rfd;
					fc->ra_slot[0] = ra0;
					fc->ra_slot[1] = ra1;
					fc->fast_v5    = 1;

					// Find starting offset of first cdzs hunk and launch async reader thread
					uint64_t start_off = 0;
					int found_cdzs_off = 0;
					for (uint32_t hi = 0; hi < fc->hdr->hunkcount; hi++) {
						const uint8_t *rm = fc->hdr->rawmap + (size_t)hi * 12U;
						uint8_t ctype = rm[0];
						if (ctype < 4U && fc->hdr->compression[ctype] == CHD_CODEC_CD_ZSTD) {
							uint32_t blen = get_be24(rm + 1);
							if (blen > 0 && blen <= fc->comp_cap) {
								start_off      = get_be48(rm + 4);
								found_cdzs_off = 1;
								break;
							}
						}
					}
					if (found_cdzs_off) {
						fc->ra_slot_off[0]   = start_off;
						fc->ra_slot_off[1]   = start_off + (uint64_t)EXTRACT_RA_SIZE;
						fc->ra_slot_state[0] = 0; // NEED_FILL
						fc->ra_slot_state[1] = 0; // NEED_FILL
						fc->ra_cur           = 0;
						fc->ra_cur_valid     = 0;
						pthread_mutex_init(&fc->ra_mu, NULL);
						pthread_cond_init(&fc->ra_cv_req, NULL);
						pthread_cond_init(&fc->ra_cv_rdy, NULL);
						if (pthread_create(&fc->ra_tid, NULL, fast_ra_thread_main, fc) == 0) {
							fc->ra_started = 1;
						} else {
							pthread_cond_destroy(&fc->ra_cv_rdy);
							pthread_cond_destroy(&fc->ra_cv_req);
							pthread_mutex_destroy(&fc->ra_mu);
						}
					}
				} else {
					free(ra0);
					free(ra1);
					close(rfd);
					for (uint32_t k = 0; k < EXTRACT_MACRO_HUNKS; k++) {
						free(fc->comp_slots[k]);
						fc->comp_slots[k] = NULL;
					}
					for (int c = 0; c < 2; c++) {
						if (fc->core[c].dctx) { ZSTD_freeDCtx(fc->core[c].dctx); fc->core[c].dctx = NULL; }
						free(fc->core[c].base_scratch); fc->core[c].base_scratch = NULL;
						free(fc->core[c].sub_scratch);  fc->core[c].sub_scratch  = NULL;
					}
				}
			}
		}
	}

	fc->core[0].chd = fc->chd[0];
	fc->core[1].chd = fc->chd[1];

	// Launch Core 1 worker thread if second handle succeeded
	if (fc->chd[1]) {
		pthread_mutex_init(&fc->mu, NULL);
		pthread_cond_init(&fc->cv_work, NULL);
		pthread_cond_init(&fc->cv_done, NULL);
		if (pthread_create(&fc->tid, NULL, fast_chd_worker_main, fc) == 0) {
			fc->worker_started = 1;
		} else {
			pthread_cond_destroy(&fc->cv_done);
			pthread_cond_destroy(&fc->cv_work);
			pthread_mutex_destroy(&fc->mu);
		}
	}
	return 0;
}

// Prefetch compressed bytes for B hunks (1..EXTRACT_MACRO_HUNKS) and wake Core 1
// immediately so Core 1 decodes in parallel while Core 0 submits the prior batch
// to FPGA HW SHA-1/CRC-16 (and async extract writer).
static void fast_chd_decode_start(fast_chd_t *fc, uint32_t h_base, uint32_t B,
                                  int verify_crc_sw, uint8_t *dst_base,
                                  int out_fast_flags[EXTRACT_MACRO_HUNKS],
                                  uint16_t out_exp_crcs[EXTRACT_MACRO_HUNKS]) {
	for (uint32_t bi = 0; bi < B; bi++) {
		fc->job_fast[bi]    = 0;
		fc->job_complen[bi] = 0;
		fc->job_crc16[bi]   = 0;
		if (fc->fast_v5) {
			const uint8_t *rm = fc->hdr->rawmap + (size_t)(h_base + bi) * 12U;
			uint8_t ctype = rm[0];
			if (ctype < 4U && fc->hdr->compression[ctype] == CHD_CODEC_CD_ZSTD) {
				uint32_t blen = get_be24(rm + 1);
				uint64_t boff = get_be48(rm + 4);
				uint16_t bcrc = get_be16(rm + 10);
				if (blen > 0 && blen <= fc->comp_cap &&
				    fast_chd_read_comp(fc, boff, blen, fc->comp_slots[bi]) == 0) {
					fc->job_fast[bi]    = 1;
					fc->job_complen[bi] = blen;
					fc->job_crc16[bi]   = bcrc;
				}
			}
		}
		if (out_fast_flags) out_fast_flags[bi] = fc->job_fast[bi];
		if (out_exp_crcs)   out_exp_crcs[bi]   = fc->job_crc16[bi];
	}

	fc->job_h_base        = h_base;
	fc->job_B             = B;
	fc->job_verify_crc_sw = verify_crc_sw;
	fc->job_dst_base      = dst_base;
	fc->job_err           = 0;
	fc->job_err_hunk      = 0;
	fc->job_err_msg[0]    = '\0';
	__atomic_store_n(&fc->job_next_bi, 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&fc->job_abort, 0, __ATOMIC_RELEASE);
	fc->batch_active = 1;

	if (fc->worker_started && B >= 2U) {
		pthread_mutex_lock(&fc->mu);
		fc->work_ready = 1;
		pthread_cond_signal(&fc->cv_work);
		pthread_mutex_unlock(&fc->mu);
	}
}

// Core 0 joins Core 1's atomic work-stealing loop to finish all remaining hunks
// in the active macro-batch, then synchronizes with Core 1.
static int fast_chd_decode_finish(fast_chd_t *fc, char *errbuf, size_t errlen) {
	if (!fc->batch_active) return 0;

	uint64_t dt0 = telemetry_now_ns();
	uint32_t eh0 = 0;
	char emsg0[128] = {0};
	int rc0 = decode_steal_loop(fc, 0, fc->job_h_base, fc->job_B,
	                            fc->job_verify_crc_sw, fc->job_dst_base,
	                            &eh0, emsg0, sizeof(emsg0));

	int rc1 = 0;
	uint32_t eh1 = 0;
	char emsg1[128] = {0};
	if (fc->worker_started) {
		pthread_mutex_lock(&fc->mu);
		while (fc->work_ready) {
			pthread_cond_wait(&fc->cv_done, &fc->mu);
		}
		rc1 = fc->job_err;
		eh1 = fc->job_err_hunk;
		snprintf(emsg1, sizeof(emsg1), "%s", fc->job_err_msg);
		pthread_mutex_unlock(&fc->mu);
	}
	fc->batch_active = 0;
	fc->arm_decode_ns += telemetry_now_ns() - dt0;

	if (rc0 != 0) {
		snprintf(errbuf, errlen, "Decode failed at hunk %u/%u: %s",
		         eh0, fc->hdr->hunkcount, emsg0);
		return -1;
	}
	if (rc1 != 0) {
		snprintf(errbuf, errlen, "Decode failed at hunk %u/%u: %s",
		         eh1, fc->hdr->hunkcount, emsg1);
		return -1;
	}
	return 0;
}

static inline int check_cancelled(chd_cancel_cb cb, void *ud) {
	return (cb && cb(ud)) ? 1 : 0;
}

// Pipelined 4-hunk FPGA HW SHA-1 + 4x HW CRC-16 feeder for macro-batches (up to 16 hunks).
// Leaves the final 4-hunk sub-batch in-flight on the FPGA so hardware hashing overlaps
// with dual-core ARM decoding of the next macro-batch.
typedef struct {
	uint32_t h_base;
	uint32_t B;
	size_t   batch_bytes;
	int      can_hw_crc16;
	int      fast[EXTRACT_MACRO_HUNKS];
	uint16_t crcs[EXTRACT_MACRO_HUNKS];
} macro_meta_t;

typedef struct {
	int      inflight;
	int      hw_crc;
	uint32_t sub_B;
	uint32_t sub_h_base;
	int      fast[ACCEL_MAX_LANES];
	uint16_t crcs[ACCEL_MAX_LANES];
} sha_pipe_t;

static int sha_pipe_collect(sha_pipe_t *sp, accel_backend_t *accel,
                            chd_telemetry_t *telem, char *errbuf, size_t errlen) {
	if (!sp->inflight) return 0;
	uint16_t hw_crcs[ACCEL_MAX_LANES] = {0};
	if (accel_sha1_update_collect_crc(accel, 0, sp->hw_crc, hw_crcs, NULL) != 0) {
		sp->inflight = 0;
		snprintf(errbuf, errlen, "FPGA HW SHA-1 collect failed");
		return -1;
	}
	if (telem) {
		telem->fpga_sha1_ns += accel->last_hw_wait_ns;
		telem->fpga_wait_ns += accel->last_hw_wait_ns;
	}
	sp->inflight = 0;
	if (sp->hw_crc) {
		for (uint32_t bi = 0; bi < sp->sub_B; bi++) {
			if (sp->fast[bi] && hw_crcs[bi] != sp->crcs[bi]) {
				snprintf(errbuf, errlen, "Corrupt CHD: hunk %u HW CRC-16 mismatch",
				         sp->sub_h_base + bi);
				return -1;
			}
		}
	}
	return 0;
}

typedef void (*sha_idle_prog_cb)(uint32_t done_hunks, void *userdata);

static int sha_pipe_feed_macro(sha_pipe_t *sp, accel_backend_t *accel,
                               const uint8_t *buf, const macro_meta_t *m,
                               uint32_t hunkbytes, chd_telemetry_t *telem,
                               chd_cancel_cb cancel_cb, void *cancel_userdata,
                               sha_idle_prog_cb idle_prog_cb, void *idle_prog_ud,
                               int *cancelled_out,
                               char *errbuf, size_t errlen) {
	size_t off = 0;
	for (uint32_t s = 0; s < m->B; s += ACCEL_MAX_LANES) {
		uint32_t sub_B = m->B - s;
		if (sub_B > ACCEL_MAX_LANES) sub_B = ACCEL_MAX_LANES;

		size_t sub_bytes = m->batch_bytes - off;
		size_t max_sub   = (size_t)sub_B * hunkbytes;
		if (sub_bytes > max_sub) sub_bytes = max_sub;

		// Collect previous in-flight FPGA SHA-1/CRC-16 first so mailbox is idle
		if (sha_pipe_collect(sp, accel, telem, errbuf, errlen) != 0) {
			return -1;
		}
		// Safe idle-mailbox window: check live cancellation & update HDMI progress
		if (s == 0) {
			if (check_cancelled(cancel_cb, cancel_userdata)) {
				if (cancelled_out) *cancelled_out = 1;
				return 1;
			}
			if (idle_prog_cb) {
				idle_prog_cb(m->h_base, idle_prog_ud);
			}
		}

		int sub_hw_crc = (m->can_hw_crc16 && sub_bytes == max_sub);
		if (accel_sha1_update_submit_crc(accel, buf + off, sub_bytes, 0,
		                                 sub_hw_crc, (uint16_t)hunkbytes) != 1) {
			snprintf(errbuf, errlen, "FPGA HW SHA-1 submit failed");
			return -1;
		}
		if (telem) {
			telem->fpga_ddr_wr_ns += accel->last_ddr_wr_ns;
			telem->fpga_sha1_ns   += accel->last_hw_wait_ns;
			telem->fpga_wait_ns   += accel->last_ddr_wr_ns + accel->last_hw_wait_ns;
		}
		sp->inflight   = 1;
		sp->hw_crc     = sub_hw_crc;
		sp->sub_B      = sub_B;
		sp->sub_h_base = m->h_base + s;
		for (uint32_t bi = 0; bi < sub_B; bi++) {
			sp->fast[bi] = m->fast[s + bi];
			sp->crcs[bi] = m->crcs[s + bi];
		}
		off += sub_bytes;
	}
	return 0;
}

static void prepare_macro_meta(macro_meta_t *m, uint32_t h_base, uint32_t B,
                               uint32_t hunkbytes, uint64_t *remaining_io,
                               int use_hw_sha1) {
	uint64_t batch_bytes64 = 0;
	uint64_t rem = *remaining_io;
	for (uint32_t bi = 0; bi < B; bi++) {
		uint64_t take = (rem < hunkbytes) ? rem : hunkbytes;
		batch_bytes64 += take;
		rem           -= take;
	}
	*remaining_io   = rem;
	m->h_base       = h_base;
	m->B            = B;
	m->batch_bytes  = (size_t)batch_bytes64;
	m->can_hw_crc16 = (use_hw_sha1 &&
	                   m->batch_bytes == (size_t)B * hunkbytes &&
	                   hunkbytes <= 65535U);
}

// ============================================================================
// High-Speed Dual-Core NEON + FPGA HW SHA-1/CRC-16 CHD Verifier
// ============================================================================

static int sha1_is_all_zero(const uint8_t h[20]) {
	for (int i = 0; i < 20; i++) {
		if (h[i] != 0) return 0;
	}
	return 1;
}

typedef struct {
	chd_progress_cb  progress_cb;
	void            *progress_userdata;
	chd_telemetry_t *telem;
	uint32_t         total_hunks;
	uint64_t         vt0;
	uint64_t         last_cb_ns;
} verify_idle_prog_t;

static void verify_on_idle_prog(uint32_t done_hunks, void *ud) {
	verify_idle_prog_t *vp = (verify_idle_prog_t *)ud;
	if (!vp->progress_cb) return;
	uint64_t now = telemetry_now_ns();
	if (now - vp->last_cb_ns > 180000000ULL) {
		if (vp->telem) vp->telem->verify_ns = now - vp->vt0;
		vp->progress_cb("VERIFYING", done_hunks, vp->total_hunks, vp->telem, vp->progress_userdata);
		vp->last_cb_ns = now;
	}
}

int chd_fast_verify_file(const char *chd_path,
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
	fast_chd_t fc;
	if (fast_chd_open(&fc, chd_path, errbuf, errlen) != 0) {
		return -1;
	}
	const chd_header *hdr = fc.hdr;

	const uint8_t *target_rawsha1 = expected_rawsha1;
	if (expected_rawsha1 != NULL) {
		if (memcmp(hdr->rawsha1, expected_rawsha1, 20) != 0 ||
		    (expected_sha1 != NULL && memcmp(hdr->sha1, expected_sha1, 20) != 0)) {
			snprintf(errbuf, errlen, "Verify failed: header SHA-1 mismatch");
			fast_chd_close(&fc);
			return -1;
		}
	} else {
		if (hdr->version < 3) {
			snprintf(errbuf, errlen, "Verify failed: unsupported legacy CHD version %u", hdr->version);
			fast_chd_close(&fc);
			return -1;
		}
		target_rawsha1 = (hdr->version >= 4) ? hdr->rawsha1 : hdr->sha1;
		if (sha1_is_all_zero(target_rawsha1)) {
			snprintf(errbuf, errlen, "Verify failed: CHD header rawsha1 is empty/incomplete");
			fast_chd_close(&fc);
			return -1;
		}
		if (telem) {
			telem->raw_bytes_in = hdr->logicalbytes;
			telem->total_hunks  = hdr->hunkcount;
		}
	}

	const uint32_t batch_hunks = (hdr->hunkbytes <= 20480U) ? EXTRACT_MACRO_HUNKS : 1U;
	const size_t   vbuf_sz     = (size_t)batch_hunks * hdr->hunkbytes;
	const size_t   sub_max_sz  = (size_t)((batch_hunks < ACCEL_MAX_LANES) ? batch_hunks : ACCEL_MAX_LANES) * hdr->hunkbytes;

	int use_hw_sha1 = 0;
	if (accel && accel->fpga_has_sha1 && sub_max_sz <= ACCEL_MAX_SHA_CHUNK) {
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
		fast_chd_close(&fc);
		return -1;
	}
	uint8_t *vbuf[2] = { (uint8_t *)m0, (uint8_t *)m1 };

	sha1_ctx_t   sha;
	sha_pipe_t   sp;
	macro_meta_t meta[2];
	memset(&sp, 0, sizeof(sp));
	if (!use_hw_sha1) sha1_init(&sha);

	uint64_t remaining  = hdr->logicalbytes;
	uint64_t last_cb_ns = telemetry_now_ns();
	verify_idle_prog_t vprog = { progress_cb, progress_userdata, telem, hdr->hunkcount, vt0, last_cb_ns };
	uint8_t  actual_rawsha1[20];
	uint32_t h_next     = 0;
	int      cur        = 0;
	int      ret_code   = -1;

	// Prologue: decode first macro-batch (0..B0) across both ARM cores
	{
		uint32_t B0 = hdr->hunkcount;
		if (B0 > batch_hunks) B0 = batch_hunks;
		prepare_macro_meta(&meta[0], 0, B0, hdr->hunkbytes, &remaining, use_hw_sha1);
		fast_chd_decode_start(&fc, 0, B0, !meta[0].can_hw_crc16, vbuf[0],
		                      meta[0].fast, meta[0].crcs);
		if (fast_chd_decode_finish(&fc, errbuf, errlen) != 0) {
			goto verify_cleanup;
		}
		h_next = B0;
	}

	// Main overlapped pipeline:
	//   Async Reader Thread (2x4 MiB) || Core 1 decoding Batch N+1 || Core 0 feeding Batch N to FPGA SHA-1
	for (;;) {
		int next_slot    = cur ^ 1;
		int next_started = 0;

		if (h_next < hdr->hunkcount) {
			uint32_t Bn = hdr->hunkcount - h_next;
			if (Bn > batch_hunks) Bn = batch_hunks;
			prepare_macro_meta(&meta[next_slot], h_next, Bn, hdr->hunkbytes, &remaining, use_hw_sha1);
			fast_chd_decode_start(&fc, h_next, Bn, !meta[next_slot].can_hw_crc16,
			                      vbuf[next_slot], meta[next_slot].fast, meta[next_slot].crcs);
			h_next      += Bn;
			next_started = 1;
		}

		// Process already-decoded macro-batch in vbuf[cur] while Core 1 decodes vbuf[next_slot]
		if (use_hw_sha1) {
			int cancelled = 0;
			int frc = sha_pipe_feed_macro(&sp, accel, vbuf[cur], &meta[cur], hdr->hunkbytes,
			                              NULL, cancel_cb, cancel_userdata,
			                              verify_on_idle_prog, &vprog,
			                              &cancelled, errbuf, errlen);
			if (frc == 1 || cancelled) {
				ret_code = 1;
				goto verify_cleanup;
			}
			if (frc != 0) {
				goto verify_cleanup;
			}
		} else {
			sha1_update(&sha, vbuf[cur], meta[cur].batch_bytes);
			if (check_cancelled(cancel_cb, cancel_userdata)) {
				ret_code = 1;
				goto verify_cleanup;
			}
			uint64_t now = telemetry_now_ns();
			if (progress_cb && (!next_started || now - last_cb_ns > 150000000ULL)) {
				if (telem) telem->verify_ns = now - vt0;
				progress_cb("VERIFYING", meta[cur].h_base + meta[cur].B,
				            hdr->hunkcount, telem, progress_userdata);
				last_cb_ns = now;
			}
		}

		if (!next_started) break;

		// Core 0 joins Core 1 work-stealing loop to finish Batch N+1 while FPGA hashes trailing sub-batch of N
		if (fast_chd_decode_finish(&fc, errbuf, errlen) != 0) {
			goto verify_cleanup;
		}
		cur = next_slot;
	}

	if (use_hw_sha1) {
		if (sha_pipe_collect(&sp, accel, NULL, errbuf, errlen) != 0) {
			goto verify_cleanup;
		}
		int used = 0;
		if (accel_sha1_final(accel, actual_rawsha1, &used) != 0) {
			snprintf(errbuf, errlen, "Verify failed: FPGA SHA-1 final error");
			goto verify_cleanup;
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
	fast_chd_close(&fc);

	if (telem) telem->verify_ns = telemetry_now_ns() - vt0;

	if (memcmp(actual_rawsha1, target_rawsha1, 20) != 0) {
		snprintf(errbuf, errlen, "Verify failed: decompressed rawsha1 mismatch!");
		return -1;
	}
	return 0;

verify_cleanup:
	fast_chd_decode_abort(&fc);
	if (sp.inflight) {
		accel_sha1_update_collect_crc(accel, 0, 0, NULL, NULL);
	}
	free(vbuf[0]);
	free(vbuf[1]);
	fast_chd_close(&fc);
	return ret_code;
}

// ============================================================================
// Double-Buffered Async Raw-FD Writer (for Extraction Output)
// ============================================================================

typedef struct {
	int             fd;
	uint8_t        *buf[2];
	size_t          cap;
	int             cur;
	size_t          cur_len;
	int             bg_idx;
	size_t          bg_len;
	int             bg_busy;
	int             stop;
	int             err;
	int             started;
	uint64_t        bg_write_ns;
	pthread_mutex_t mu;
	pthread_cond_t  cv_work;
	pthread_cond_t  cv_done;
	pthread_t       tid;
} ext_writer_t;

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (w == 0) return -1;
		off += (size_t)w;
	}
	return 0;
}

static void *ext_writer_thread(void *arg) {
	ext_writer_t *ew = (ext_writer_t *)arg;
	pthread_mutex_lock(&ew->mu);
	for (;;) {
		while (!ew->bg_busy && !ew->stop) {
			pthread_cond_wait(&ew->cv_work, &ew->mu);
		}
		if (!ew->bg_busy && ew->stop) break;

		int    idx = ew->bg_idx;
		size_t len = ew->bg_len;
		pthread_mutex_unlock(&ew->mu);

		uint64_t t0 = telemetry_now_ns();
		int rc = (len > 0) ? write_all_fd(ew->fd, ew->buf[idx], len) : 0;
		uint64_t dt = telemetry_now_ns() - t0;

		pthread_mutex_lock(&ew->mu);
		ew->bg_write_ns += dt;
		if (rc != 0) ew->err = (errno != 0) ? errno : EIO;
		ew->bg_busy = 0;
		pthread_cond_signal(&ew->cv_done);
	}
	pthread_mutex_unlock(&ew->mu);
	return NULL;
}

static int ext_writer_alloc(ext_writer_t *ew) {
	memset(ew, 0, sizeof(*ew));
	ew->fd  = -1;
	ew->cap = EXTRACT_AW_BUF_SIZE;
	ew->buf[0] = (uint8_t *)malloc(ew->cap);
	ew->buf[1] = (uint8_t *)malloc(ew->cap);
	if (!ew->buf[0] || !ew->buf[1]) {
		free(ew->buf[0]);
		free(ew->buf[1]);
		ew->buf[0] = ew->buf[1] = NULL;
		return -1;
	}
	return 0;
}

static void ext_writer_free(ext_writer_t *ew) {
	free(ew->buf[0]);
	free(ew->buf[1]);
	ew->buf[0] = ew->buf[1] = NULL;
}

static int ext_writer_open_fd(ext_writer_t *ew, int fd) {
	ew->fd          = fd;
	ew->cur         = 0;
	ew->cur_len     = 0;
	ew->bg_busy     = 0;
	ew->stop        = 0;
	ew->err         = 0;
	ew->bg_write_ns = 0;
	pthread_mutex_init(&ew->mu, NULL);
	pthread_cond_init(&ew->cv_work, NULL);
	pthread_cond_init(&ew->cv_done, NULL);
	if (pthread_create(&ew->tid, NULL, ext_writer_thread, ew) != 0) {
		pthread_cond_destroy(&ew->cv_done);
		pthread_cond_destroy(&ew->cv_work);
		pthread_mutex_destroy(&ew->mu);
		ew->fd = -1;
		return -1;
	}
	ew->started = 1;
	return 0;
}

static int ext_writer_flush_cur(ext_writer_t *ew, uint64_t *wait_ns) {
	if (ew->cur_len == 0) return 0;
	uint64_t t0 = telemetry_now_ns();
	pthread_mutex_lock(&ew->mu);
	while (ew->bg_busy) {
		pthread_cond_wait(&ew->cv_done, &ew->mu);
	}
	int err = ew->err;
	if (!err) {
		ew->bg_idx  = ew->cur;
		ew->bg_len  = ew->cur_len;
		ew->bg_busy = 1;
		pthread_cond_signal(&ew->cv_work);
	}
	pthread_mutex_unlock(&ew->mu);
	if (wait_ns) *wait_ns += telemetry_now_ns() - t0;
	if (err) {
		errno = err;
		return -1;
	}
	ew->cur    ^= 1;
	ew->cur_len = 0;
	return 0;
}

static int ext_writer_append(ext_writer_t *ew, const void *data, size_t len, uint64_t *wait_ns) {
	const uint8_t *p = (const uint8_t *)data;
	while (len > 0) {
		size_t space = ew->cap - ew->cur_len;
		if (space == 0) {
			if (ext_writer_flush_cur(ew, wait_ns) != 0) return -1;
			space = ew->cap;
		}
		size_t chunk = (len < space) ? len : space;
		memcpy(ew->buf[ew->cur] + ew->cur_len, p, chunk);
		ew->cur_len += chunk;
		p           += chunk;
		len         -= chunk;
	}
	return 0;
}

static int ext_writer_finish(ext_writer_t *ew, uint64_t *wait_ns, uint64_t *sync_ns, uint64_t *bg_ns) {
	if (!ew->started) return 0;
	if (ew->cur_len > 0) {
		if (ext_writer_flush_cur(ew, wait_ns) != 0) return -1;
	}
	uint64_t t0 = telemetry_now_ns();
	pthread_mutex_lock(&ew->mu);
	while (ew->bg_busy) {
		pthread_cond_wait(&ew->cv_done, &ew->mu);
	}
	ew->stop = 1;
	pthread_cond_signal(&ew->cv_work);
	int err = ew->err;
	pthread_mutex_unlock(&ew->mu);
	pthread_join(ew->tid, NULL);
	ew->started = 0;
	if (wait_ns) *wait_ns += telemetry_now_ns() - t0;

	pthread_cond_destroy(&ew->cv_done);
	pthread_cond_destroy(&ew->cv_work);
	pthread_mutex_destroy(&ew->mu);

	if (err) {
		close(ew->fd);
		ew->fd = -1;
		errno = err;
		return -1;
	}
	uint64_t s0 = telemetry_now_ns();
	int frc = fsync(ew->fd);
	uint64_t sdt = telemetry_now_ns() - s0;
	close(ew->fd);
	ew->fd = -1;
	if (sync_ns) *sync_ns += sdt;
	if (wait_ns) *wait_ns += sdt;
	if (bg_ns)   *bg_ns   += ew->bg_write_ns + sdt;
	return (frc == 0) ? 0 : -1;
}

static uint64_t ext_writer_get_bg_write_ns(ext_writer_t *ew) {
	if (!ew->started) return ew->bg_write_ns;
	pthread_mutex_lock(&ew->mu);
	uint64_t v = ew->bg_write_ns;
	pthread_mutex_unlock(&ew->mu);
	return v;
}

static void ext_writer_abort(ext_writer_t *ew) {
	if (ew->started) {
		pthread_mutex_lock(&ew->mu);
		ew->stop = 1;
		pthread_cond_signal(&ew->cv_work);
		pthread_mutex_unlock(&ew->mu);
		pthread_join(ew->tid, NULL);
		ew->started = 0;
		pthread_cond_destroy(&ew->cv_done);
		pthread_cond_destroy(&ew->cv_work);
		pthread_mutex_destroy(&ew->mu);
	}
	if (ew->fd >= 0) {
		close(ew->fd);
		ew->fd = -1;
	}
}

// ============================================================================
// CHD CD-ROM Metadata Parser (CHT2 / CHGD / CHTR / CHCD)
// ============================================================================

typedef struct {
	int      track_num;
	char     cue_type[24];  // "MODE1/2352", "MODE2/2352", "AUDIO", etc.
	uint32_t sector_size;   // 2352, 2048, 2336, 2324
	uint32_t iso_offset;    // offset of 2048B user data within sector, or UINT32_MAX if non-ISO
	int      is_audio;
	uint32_t frames;
	uint32_t pad_frames;
	uint32_t pregap;
	int      pregap_in_file; // 1 if PGTYPE starts with 'V' (stored in CHD frames -> INDEX 00/01)
	uint32_t postgap;
} chd_track_info_t;

static int parse_track_type(const char *tstr, chd_track_info_t *tr) {
	tr->is_audio   = 0;
	tr->iso_offset = UINT32_MAX;
	if (strcasecmp(tstr, "MODE1_RAW") == 0) {
		snprintf(tr->cue_type, sizeof(tr->cue_type), "MODE1/2352");
		tr->sector_size = 2352;
		tr->iso_offset  = 16;
		return 0;
	}
	if (strcasecmp(tstr, "MODE1") == 0) {
		snprintf(tr->cue_type, sizeof(tr->cue_type), "MODE1/2048");
		tr->sector_size = 2048;
		tr->iso_offset  = 0;
		return 0;
	}
	if (strcasecmp(tstr, "MODE2_RAW") == 0) {
		snprintf(tr->cue_type, sizeof(tr->cue_type), "MODE2/2352");
		tr->sector_size = 2352;
		tr->iso_offset  = 24; // Mode 2 Form 1 user data starts at byte 24
		return 0;
	}
	if (strcasecmp(tstr, "MODE2") == 0 || strcasecmp(tstr, "MODE2_FORM_MIX") == 0) {
		snprintf(tr->cue_type, sizeof(tr->cue_type), "MODE2/2336");
		tr->sector_size = 2336;
		tr->iso_offset  = 8;
		return 0;
	}
	if (strcasecmp(tstr, "MODE2_FORM1") == 0) {
		snprintf(tr->cue_type, sizeof(tr->cue_type), "MODE2/2048");
		tr->sector_size = 2048;
		tr->iso_offset  = 0;
		return 0;
	}
	if (strcasecmp(tstr, "MODE2_FORM2") == 0) {
		snprintf(tr->cue_type, sizeof(tr->cue_type), "MODE2/2324");
		tr->sector_size = 2324;
		tr->iso_offset  = UINT32_MAX;
		return 0;
	}
	if (strcasecmp(tstr, "AUDIO") == 0) {
		snprintf(tr->cue_type, sizeof(tr->cue_type), "AUDIO");
		tr->sector_size = 2352;
		tr->is_audio    = 1;
		tr->iso_offset  = UINT32_MAX;
		return 0;
	}
	return -1;
}

static int cmp_track_num(const void *a, const void *b) {
	const chd_track_info_t *ta = (const chd_track_info_t *)a;
	const chd_track_info_t *tb = (const chd_track_info_t *)b;
	return (ta->track_num < tb->track_num) ? -1 : (ta->track_num > tb->track_num) ? 1 : 0;
}

static int parse_chd_cd_tracks(chd_file *chd, uint64_t logical_frames,
                               chd_track_info_t tracks[CUE_MAX_TRACKS],
                               int *num_tracks_out, char *errbuf, size_t errlen) {
	int count = 0;
	char buf[512];
	uint32_t res_len = 0, res_tag = 0;
	uint8_t  res_flags = 0;

	// 1. Try CHT2 (standard modern CHD v5 CD metadata)
	for (uint32_t idx = 0; count < CUE_MAX_TRACKS; idx++) {
		chd_error err = chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, idx,
		                                 buf, sizeof(buf) - 1, &res_len, &res_tag, &res_flags);
		if (err != CHDERR_NONE) break;
		buf[res_len < sizeof(buf) ? res_len : sizeof(buf) - 1] = '\0';

		int tnum = 0;
		char ttype[32] = {0}, sub[32] = {0}, pgtype[32] = {0}, pgsub[32] = {0};
		unsigned frames = 0, pregap = 0, postgap = 0;
		if (sscanf(buf, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%u PREGAP:%u PGTYPE:%31s PGSUB:%31s POSTGAP:%u",
		           &tnum, ttype, sub, &frames, &pregap, pgtype, pgsub, &postgap) < 4) {
			continue;
		}
		chd_track_info_t *tr = &tracks[count];
		memset(tr, 0, sizeof(*tr));
		if (parse_track_type(ttype, tr) != 0) {
			snprintf(errbuf, errlen, "Unsupported CHD track %d type '%s'", tnum, ttype);
			return -1;
		}
		tr->track_num      = tnum;
		tr->frames         = frames;
		tr->pad_frames     = (frames % 4U == 0U) ? 0U : (4U - (frames % 4U));
		tr->pregap         = pregap;
		tr->pregap_in_file = (pgtype[0] == 'V' || pgtype[0] == 'v') ? 1 : 0;
		tr->postgap        = postgap;
		count++;
	}

	// 2. Try CHGD (GD-ROM / Dreamcast track metadata)
	if (count == 0) {
		for (uint32_t idx = 0; count < CUE_MAX_TRACKS; idx++) {
			chd_error err = chd_get_metadata(chd, GDROM_TRACK_METADATA_TAG, idx,
			                                 buf, sizeof(buf) - 1, &res_len, &res_tag, &res_flags);
			if (err != CHDERR_NONE) break;
			buf[res_len < sizeof(buf) ? res_len : sizeof(buf) - 1] = '\0';

			int tnum = 0;
			char ttype[32] = {0}, sub[32] = {0}, pgtype[32] = {0}, pgsub[32] = {0};
			unsigned frames = 0, pad = 0, pregap = 0, postgap = 0;
			if (sscanf(buf, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%u PAD:%u PREGAP:%u PGTYPE:%31s PGSUB:%31s POSTGAP:%u",
			           &tnum, ttype, sub, &frames, &pad, &pregap, pgtype, pgsub, &postgap) < 4) {
				continue;
			}
			chd_track_info_t *tr = &tracks[count];
			memset(tr, 0, sizeof(*tr));
			if (parse_track_type(ttype, tr) != 0) {
				snprintf(errbuf, errlen, "Unsupported GD-ROM track %d type '%s'", tnum, ttype);
				return -1;
			}
			tr->track_num      = tnum;
			tr->frames         = frames;
			tr->pad_frames     = (pad > 0) ? pad : ((frames % 4U == 0U) ? 0U : (4U - (frames % 4U)));
			tr->pregap         = pregap;
			tr->pregap_in_file = (pgtype[0] == 'V' || pgtype[0] == 'v') ? 1 : 0;
			tr->postgap        = postgap;
			count++;
		}
	}

	// 3. Try CHTR (CHD v3/v4 CD track metadata)
	if (count == 0) {
		for (uint32_t idx = 0; count < CUE_MAX_TRACKS; idx++) {
			chd_error err = chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, idx,
			                                 buf, sizeof(buf) - 1, &res_len, &res_tag, &res_flags);
			if (err != CHDERR_NONE) break;
			buf[res_len < sizeof(buf) ? res_len : sizeof(buf) - 1] = '\0';

			int tnum = 0;
			char ttype[32] = {0}, sub[32] = {0};
			unsigned frames = 0;
			if (sscanf(buf, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%u",
			           &tnum, ttype, sub, &frames) < 4) {
				continue;
			}
			chd_track_info_t *tr = &tracks[count];
			memset(tr, 0, sizeof(*tr));
			if (parse_track_type(ttype, tr) != 0) {
				snprintf(errbuf, errlen, "Unsupported CHTR track %d type '%s'", tnum, ttype);
				return -1;
			}
			tr->track_num  = tnum;
			tr->frames     = frames;
			tr->pad_frames = (frames % 4U == 0U) ? 0U : (4U - (frames % 4U));
			count++;
		}
	}

	// 4. Try CHCD (legacy binary CHD v3 TOC: 4B numtrks + 99 * 24B track descriptors)
	if (count == 0) {
		uint8_t old_toc[4 + 99 * 24];
		chd_error err = chd_get_metadata(chd, CDROM_OLD_METADATA_TAG, 0,
		                                 old_toc, sizeof(old_toc), &res_len, &res_tag, &res_flags);
		if (err == CHDERR_NONE && res_len >= 4U) {
			uint32_t ntrks = get_be32(old_toc);
			if (ntrks > 0 && ntrks <= CUE_MAX_TRACKS && res_len >= 4U + ntrks * 24U) {
				for (uint32_t i = 0; i < ntrks; i++) {
					const uint8_t *p = old_toc + 4U + i * 24U;
					uint32_t trktype  = get_be32(p + 0);
					uint32_t datasize = get_be32(p + 8);
					uint32_t frames   = get_be32(p + 16);
					uint32_t extra    = get_be32(p + 20);
					chd_track_info_t *tr = &tracks[count];
					memset(tr, 0, sizeof(*tr));
					tr->track_num  = (int)(i + 1U);
					tr->frames     = frames;
					tr->pad_frames = extra;
					// Legacy MAME cdrom.h trktype enum: 0=MODE1, 1=MODE1_RAW, 2=MODE2,
					// 3=MODE2_FORM1, 4=MODE2_FORM2, 5=MODE2_FORM_MIX, 6=MODE2_RAW, 7=AUDIO
					const char *tname = "MODE1_RAW";
					switch (trktype) {
						case 0: tname = "MODE1"; break;
						case 1: tname = "MODE1_RAW"; break;
						case 2: tname = "MODE2"; break;
						case 3: tname = "MODE2_FORM1"; break;
						case 4: tname = "MODE2_FORM2"; break;
						case 5: tname = "MODE2_FORM_MIX"; break;
						case 6: tname = "MODE2_RAW"; break;
						case 7: tname = "AUDIO"; break;
						default:
							tname = (datasize == 2048U) ? "MODE1" : "MODE1_RAW";
							break;
					}
					parse_track_type(tname, tr);
					count++;
				}
			}
		}
	}

	if (count == 0) {
		snprintf(errbuf, errlen, "CHD does not contain CD-ROM track metadata (HDD/LD CHDs unsupported)");
		return -1;
	}
	if (count > 1) {
		qsort(tracks, (size_t)count, sizeof(chd_track_info_t), cmp_track_num);
	}

	uint64_t total_meta_frames = 0;
	uint64_t min_needed_frames = 0;
	for (int i = 0; i < count; i++) {
		const chd_track_info_t *tr = &tracks[i];
		if (tr->track_num < 1 || tr->track_num > 99) {
			snprintf(errbuf, errlen, "Invalid CHD track number %d (expected 1..99)", tr->track_num);
			return -1;
		}
		if (i > 0 && tr->track_num == tracks[i - 1].track_num) {
			snprintf(errbuf, errlen, "Duplicate CHD track number %d in metadata", tr->track_num);
			return -1;
		}
		if (tr->frames == 0 || tr->frames > EXTRACT_MAX_TOTAL_FRAMES ||
		    tr->pad_frames > EXTRACT_MAX_TOTAL_FRAMES ||
		    tr->pregap > EXTRACT_MAX_TOTAL_FRAMES ||
		    tr->postgap > EXTRACT_MAX_TOTAL_FRAMES) {
			snprintf(errbuf, errlen, "Invalid CHD track %d frame geometry (frames=%u pad=%u)",
			         tr->track_num, tr->frames, tr->pad_frames);
			return -1;
		}
		if (tr->pregap_in_file && tr->pregap > tr->frames) {
			snprintf(errbuf, errlen, "Invalid CHD track %d pregap (%u > frames %u)",
			         tr->track_num, tr->pregap, tr->frames);
			return -1;
		}
		uint64_t tr_span = (uint64_t)tr->frames + (uint64_t)tr->pad_frames;
		if (tr_span > EXTRACT_MAX_TOTAL_FRAMES - total_meta_frames) {
			snprintf(errbuf, errlen, "CHD total track frame count exceeds safe limit");
			return -1;
		}
		min_needed_frames = (i + 1 < count) ? (total_meta_frames + tr_span)
		                                    : (total_meta_frames + (uint64_t)tr->frames);
		total_meta_frames += tr_span;
	}
	if (logical_frames < min_needed_frames) {
		snprintf(errbuf, errlen, "CHD logical length (%" PRIu64 " frames) is shorter than track metadata (%" PRIu64 " frames)",
		         logical_frames, min_needed_frames);
		return -1;
	}

	*num_tracks_out = count;
	return 0;
}

// ============================================================================
// Secure Path / Temp File Helpers
// ============================================================================

static uint32_t random_u32(void) {
	uint32_t v = 0;
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t r = read(fd, &v, sizeof(v));
		close(fd);
		if (r == (ssize_t)sizeof(v)) return v;
	}
	return (uint32_t)(telemetry_now_ns() ^ ((uint64_t)getpid() << 16));
}

static void fsync_dir_path(const char *dir_path) {
	int dfd = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd >= 0) {
		fsync(dfd);
		close(dfd);
	}
}

static int create_unique_tmp_fd(const char *base_path, char *tmp_path_out, size_t tmp_sz) {
	for (int attempt = 0; attempt < 32; attempt++) {
		uint32_t rnd = random_u32();
		int n = snprintf(tmp_path_out, tmp_sz, "%s.tmp.%08x", base_path, rnd);
		if (n < 0 || (size_t)n >= tmp_sz) {
			errno = ENAMETOOLONG;
			return -1;
		}
		int fd = open(tmp_path_out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
		if (fd >= 0) return fd;
		if (errno != EEXIST) return -1;
	}
	errno = EEXIST;
	return -1;
}

static void format_msf(uint32_t frames, char out[16]) {
	uint32_t mins = frames / (60U * 75U);
	uint32_t rem  = frames % (60U * 75U);
	uint32_t secs = rem / 75U;
	uint32_t frm  = rem % 75U;
	snprintf(out, 16, "%02u:%02u:%02u", mins, secs, frm);
}

static int sanitize_disc_name(const char *src, char *dst, size_t dst_sz) {
	// Strip leading dots so extracted folders/files are never hidden or traversal-like
	while (*src == '.') src++;
	size_t w = 0;
	for (size_t i = 0; src[i] != '\0' && w + 1 < dst_sz; i++) {
		unsigned char c = (unsigned char)src[i];
		// Replace control chars, path separators, quotes, and FAT/exFAT illegal characters
		if (c < 0x20 || c == '/' || c == '\\' || c == '"' ||
		    c == ':' || c == '*' || c == '?' || c == '<' || c == '>' || c == '|') {
			dst[w++] = '_';
		} else {
			dst[w++] = (char)c;
		}
	}
	dst[w] = '\0';
	while (w > 0 && dst[w - 1] == '.') dst[--w] = '\0';
	if (w == 0 || strcmp(dst, ".") == 0 || strcmp(dst, "..") == 0) return -1;
	return 0;
}

// Atomically commit tmp_path -> final_path.
// When overwrite == 0, prefers non-clobbering link()+unlink() on POSIX filesystems
// and falls back to lstat()+rename() on FAT/exFAT where link() returns EPERM/ENOSYS/EOPNOTSUPP.
// Returns 0 on success, 1 if destination already exists (overwrite == 0), -1 on error.
static int commit_tmp_file(const char *tmp_path, const char *final_path,
                           int overwrite, char *errbuf, size_t errlen) {
	if (!overwrite) {
		if (link(tmp_path, final_path) == 0) {
			unlink(tmp_path);
			return 0;
		}
		if (errno == EEXIST) {
			return 1;
		}
		if (errno == EPERM || errno == ENOSYS || errno == EOPNOTSUPP) {
			struct stat st;
			if (lstat(final_path, &st) == 0) {
				return 1;
			}
			if (rename(tmp_path, final_path) != 0) {
				snprintf(errbuf, errlen, "Failed committing '%s': %s", final_path, strerror(errno));
				return -1;
			}
			return 0;
		}
		snprintf(errbuf, errlen, "Failed committing '%s': %s", final_path, strerror(errno));
		return -1;
	}
	if (rename(tmp_path, final_path) != 0) {
		snprintf(errbuf, errlen, "Failed committing '%s': %s", final_path, strerror(errno));
		return -1;
	}
	return 0;
}

// ============================================================================
// Full CHD -> CUE/BIN or ISO Extractor
// ============================================================================

typedef struct {
	chd_progress_cb  progress_cb;
	void            *progress_userdata;
	chd_telemetry_t *telem;
	fast_chd_t      *fc;
	ext_writer_t    *ew;
	uint64_t        *completed_write_bg_ns;
	uint32_t         total_hunks;
	uint64_t         last_cb_ns;
} extract_idle_prog_t;

static void extract_on_idle_prog(uint32_t done_hunks, void *ud) {
	extract_idle_prog_t *ep = (extract_idle_prog_t *)ud;
	if (!ep->progress_cb) return;
	uint64_t now = telemetry_now_ns();
	if (now - ep->last_cb_ns > 150000000ULL) {
		ep->telem->disk_read_ns     = ep->fc->disk_read_ns;
		ep->telem->disk_read_bg_ns  = fast_chd_get_bg_read_ns(ep->fc);
		ep->telem->zstd_arm_ns      = ep->fc->arm_decode_ns;
		ep->telem->disk_write_bg_ns = *ep->completed_write_bg_ns + ext_writer_get_bg_write_ns(ep->ew);
		ep->progress_cb("EXTRACTING", done_hunks, ep->total_hunks, ep->telem, ep->progress_userdata);
		ep->last_cb_ns = now;
	}
}

chd_extract_result_t chd_extract_disc(const char *chd_path,
                                      const chd_extract_opts_t *opts,
                                      accel_backend_t *accel,
                                      chd_telemetry_t *telem_out,
                                      chd_progress_cb progress_cb,
                                      void *progress_userdata,
                                      char *out_primary_path, size_t out_primary_sz,
                                      chd_extract_fmt_t *actual_fmt_out,
                                      char *errbuf, size_t errlen) {
	chd_telemetry_t local_telem;
	if (!telem_out) telem_out = &local_telem;
	telemetry_reset(telem_out);

	if (!chd_path || !opts) {
		snprintf(errbuf, errlen, "Invalid extract arguments");
		return EXTRACT_ERROR;
	}

	// Derive parent directory & disc basename
	char chd_dir[CUE_PATH_MAX];
	char raw_base[256];
	const char *slash = strrchr(chd_path, '/');
	if (slash) {
		size_t dl = (size_t)(slash - chd_path);
		if (dl == 0) {
			snprintf(chd_dir, sizeof(chd_dir), "/");
		} else {
			if (dl >= sizeof(chd_dir)) {
				snprintf(errbuf, errlen, "CHD directory path too long");
				return EXTRACT_ERROR;
			}
			memcpy(chd_dir, chd_path, dl);
			chd_dir[dl] = '\0';
		}
		snprintf(raw_base, sizeof(raw_base), "%s", slash + 1);
	} else {
		snprintf(chd_dir, sizeof(chd_dir), ".");
		snprintf(raw_base, sizeof(raw_base), "%s", chd_path);
	}
	size_t bl = strlen(raw_base);
	if (bl > 4 && strcasecmp(raw_base + bl - 4, ".chd") == 0) {
		raw_base[bl - 4] = '\0';
	}
	char disc_name[256];
	if (sanitize_disc_name(raw_base, disc_name, sizeof(disc_name)) != 0) {
		snprintf(errbuf, errlen, "Invalid CHD disc basename");
		return EXTRACT_ERROR;
	}

	// Open CHD with dual-core NEON reader + parse CD-ROM TOC metadata
	fast_chd_t fc;
	if (fast_chd_open(&fc, chd_path, errbuf, errlen) != 0) {
		return EXTRACT_ERROR;
	}
	const chd_header *hdr = fc.hdr;
	if (hdr->version < 3) {
		snprintf(errbuf, errlen, "Unsupported legacy CHD version %u (requires v3+)", hdr->version);
		fast_chd_close(&fc);
		return EXTRACT_ERROR;
	}
	if (hdr->unitbytes != CD_FRAME_SIZE ||
	    hdr->hunkbytes < CD_FRAME_SIZE ||
	    (hdr->hunkbytes % CD_FRAME_SIZE) != 0U ||
	    (hdr->logicalbytes % CD_FRAME_SIZE) != 0ULL) {
		snprintf(errbuf, errlen, "Unsupported CHD CD geometry (unitbytes=%u hunkbytes=%u)",
		         hdr->unitbytes, hdr->hunkbytes);
		fast_chd_close(&fc);
		return EXTRACT_ERROR;
	}
	const uint8_t *target_rawsha1 = (hdr->version >= 4) ? hdr->rawsha1 : hdr->sha1;
	if (sha1_is_all_zero(target_rawsha1)) {
		snprintf(errbuf, errlen, "CHD header rawsha1 is empty/incomplete");
		fast_chd_close(&fc);
		return EXTRACT_ERROR;
	}

	chd_track_info_t tracks[CUE_MAX_TRACKS];
	int num_tracks = 0;
	if (parse_chd_cd_tracks(fc.chd[0], hdr->logicalbytes / CD_FRAME_SIZE,
	                        tracks, &num_tracks, errbuf, errlen) != 0) {
		fast_chd_close(&fc);
		return EXTRACT_ERROR;
	}

	// Determine effective output format (ISO auto-falls back to CUE_SINGLE on multi-track / audio)
	chd_extract_fmt_t eff_fmt = opts->format;
	if (eff_fmt == EXTRACT_FMT_ISO) {
		if (num_tracks != 1 || tracks[0].is_audio || tracks[0].iso_offset == UINT32_MAX) {
			eff_fmt = EXTRACT_FMT_CUE_SINGLE;
		}
	}
	if (actual_fmt_out) *actual_fmt_out = eff_fmt;

	// Output directly into the same folder as the .chd file (mirrors compression placement)
	char pri_rel[300];
	char primary_final[CUE_PATH_MAX];
	int pn = snprintf(pri_rel, sizeof(pri_rel), "%s.%s",
	                  disc_name, (eff_fmt == EXTRACT_FMT_ISO) ? "iso" : "cue");
	if (pn < 0 || (size_t)pn >= sizeof(pri_rel) ||
	    safe_join_path(chd_dir, pri_rel, primary_final, sizeof(primary_final)) != 0) {
		snprintf(errbuf, errlen, "Output file path exceeds limit");
		fast_chd_close(&fc);
		return EXTRACT_ERROR;
	}
	if (out_primary_path && out_primary_sz > 0) {
		snprintf(out_primary_path, out_primary_sz, "%s", primary_final);
	}

	// Track all temp & final output files so overwrite checks and cleanup are 100% complete
	int num_data_files = (eff_fmt == EXTRACT_FMT_CUE_SPLIT) ? num_tracks : 1;
	char (*data_final)[CUE_PATH_MAX] = calloc((size_t)num_data_files, CUE_PATH_MAX);
	char (*data_tmp)[CUE_PATH_MAX]   = calloc((size_t)num_data_files, CUE_PATH_MAX);
	char (*bin_rel)[300]             = calloc((size_t)num_data_files, 300);
	char cue_tmp[CUE_PATH_MAX]       = {0};
	int  created_files               = 0;
	int  committed_files             = 0;
	int  cue_tmp_created             = 0;

	ext_writer_t ew;
	int ew_alloc_ok = 0;
	uint8_t *vbuf[2] = { NULL, NULL };
	sha_pipe_t sp;
	memset(&sp, 0, sizeof(sp));
	chd_extract_result_t ret = EXTRACT_ERROR;

	if (!data_final || !data_tmp || !bin_rel) {
		snprintf(errbuf, errlen, "Out of memory allocating output paths");
		goto cleanup;
	}

	for (int f = 0; f < num_data_files; f++) {
		int rn;
		if (eff_fmt == EXTRACT_FMT_ISO) {
			rn = snprintf(bin_rel[f], 300, "%s.iso", disc_name);
		} else if (eff_fmt == EXTRACT_FMT_CUE_SPLIT && num_tracks > 1) {
			rn = snprintf(bin_rel[f], 300, "%s (Track %02d).bin", disc_name, tracks[f].track_num);
		} else {
			rn = snprintf(bin_rel[f], 300, "%s.bin", disc_name);
		}
		if (rn < 0 || rn >= 300 ||
		    safe_join_path(chd_dir, bin_rel[f], data_final[f], CUE_PATH_MAX) != 0) {
			snprintf(errbuf, errlen, "Output data filename exceeds path limit");
			goto cleanup;
		}
	}

	// Overwrite check on primary output AND all data files before creating temp files
	if (!opts->overwrite) {
		struct stat pst;
		if (lstat(primary_final, &pst) == 0) {
			ret = EXTRACT_SKIPPED_EXISTS;
			goto cleanup;
		}
		for (int f = 0; f < num_data_files; f++) {
			if (lstat(data_final[f], &pst) == 0) {
				ret = EXTRACT_SKIPPED_EXISTS;
				goto cleanup;
			}
		}
	}

	telem_out->is_extract   = 1;
	telem_out->raw_bytes_in = fc.file_size;
	telem_out->total_hunks  = hdr->hunkcount;

	if (ext_writer_alloc(&ew) != 0) {
		snprintf(errbuf, errlen, "Out of memory allocating 16 MiB async writer");
		goto cleanup;
	}
	ew_alloc_ok = 1;

	// Open first output data file (`.iso` or `.bin`)
	{
		int fd0 = create_unique_tmp_fd(data_final[0], data_tmp[0], CUE_PATH_MAX);
		if (fd0 < 0) {
			snprintf(errbuf, errlen, "Cannot create temp output '%s': %s", data_final[0], strerror(errno));
			goto cleanup;
		}
		created_files = 1;
		if (ext_writer_open_fd(&ew, fd0) != 0) {
			close(fd0);
			snprintf(errbuf, errlen, "Cannot start async writer thread");
			goto cleanup;
		}
	}

	// Setup double-buffered 32B-aligned macro-batch buffers (16 hunks = ~313 KiB) + FPGA HW SHA-1/CRC-16
	const uint32_t batch_hunks = (hdr->hunkbytes <= 20480U) ? EXTRACT_MACRO_HUNKS : 1U;
	const size_t   vbuf_sz     = (size_t)batch_hunks * hdr->hunkbytes;
	const size_t   sub_max_sz  = (size_t)((batch_hunks < ACCEL_MAX_LANES) ? batch_hunks : ACCEL_MAX_LANES) * hdr->hunkbytes;

	int use_hw_sha1 = 0;
	if (accel && accel->fpga_has_sha1 && sub_max_sz <= ACCEL_MAX_SHA_CHUNK) {
		int used = 0;
		if (accel_sha1_init(accel, &used) == 0 && used) {
			use_hw_sha1 = 1;
		}
		telem_out->fpga_sha1_ns += accel->last_hw_wait_ns;
		telem_out->fpga_wait_ns += accel->last_hw_wait_ns;
	}

	{
		void *m0 = NULL, *m1 = NULL;
		if (posix_memalign(&m0, 32, vbuf_sz) != 0 ||
		    posix_memalign(&m1, 32, vbuf_sz) != 0 || !m0 || !m1) {
			free(m0); free(m1);
			snprintf(errbuf, errlen, "Out of memory allocating decode buffers");
			goto cleanup;
		}
		vbuf[0] = (uint8_t *)m0;
		vbuf[1] = (uint8_t *)m1;
	}

	sha1_ctx_t   sha;
	macro_meta_t meta[2];
	if (!use_hw_sha1) sha1_init(&sha);

	// Quad-overlapped extraction loop:
	//   Async Reader (2x4 MiB) || Core 1 decoding Batch N+1 || Core 0 FPGA SHA-1 + Async Writer (Batch N)
	uint64_t remaining             = hdr->logicalbytes;
	uint64_t total_written         = 0;
	uint64_t completed_write_bg_ns = 0;
	uint64_t last_cb_ns            = telemetry_now_ns();
	extract_idle_prog_t eprog      = {
		progress_cb, progress_userdata, telem_out, &fc, &ew,
		&completed_write_bg_ns, hdr->hunkcount, last_cb_ns
	};
	uint32_t h_next                = 0;
	int      cur                   = 0;

	int      cur_track     = 0;
	uint64_t track_frame   = 0;
	uint8_t  swap_sec[2352];

	// Prologue: decode first macro-batch (0..B0) across both ARM cores
	{
		uint32_t B0 = hdr->hunkcount;
		if (B0 > batch_hunks) B0 = batch_hunks;
		prepare_macro_meta(&meta[0], 0, B0, hdr->hunkbytes, &remaining, use_hw_sha1);
		fast_chd_decode_start(&fc, 0, B0, !meta[0].can_hw_crc16, vbuf[0],
		                      meta[0].fast, meta[0].crcs);
		if (fast_chd_decode_finish(&fc, errbuf, errlen) != 0) {
			goto cleanup;
		}
		h_next = B0;
	}

	for (;;) {
		int next_slot    = cur ^ 1;
		int next_started = 0;

		if (h_next < hdr->hunkcount) {
			uint32_t Bn = hdr->hunkcount - h_next;
			if (Bn > batch_hunks) Bn = batch_hunks;
			prepare_macro_meta(&meta[next_slot], h_next, Bn, hdr->hunkbytes, &remaining, use_hw_sha1);
			fast_chd_decode_start(&fc, h_next, Bn, !meta[next_slot].can_hw_crc16,
			                      vbuf[next_slot], meta[next_slot].fast, meta[next_slot].crcs);
			h_next      += Bn;
			next_started = 1;
		}

		// Hash & verify already-decoded Batch N in vbuf[cur] while Core 1 decodes Batch N+1
		if (use_hw_sha1) {
			int cancelled = 0;
			int frc = sha_pipe_feed_macro(&sp, accel, vbuf[cur], &meta[cur], hdr->hunkbytes,
			                              telem_out, opts->cancel_cb, opts->cancel_userdata,
			                              extract_on_idle_prog, &eprog,
			                              &cancelled, errbuf, errlen);
			if (frc == 1 || cancelled) {
				ret = EXTRACT_CANCELLED;
				goto cleanup;
			}
			if (frc != 0) {
				goto cleanup;
			}
		} else {
			uint64_t st0 = telemetry_now_ns();
			sha1_update(&sha, vbuf[cur], meta[cur].batch_bytes);
			telem_out->sha1_arm_ns += telemetry_now_ns() - st0;

			if (check_cancelled(opts->cancel_cb, opts->cancel_userdata)) {
				ret = EXTRACT_CANCELLED;
				goto cleanup;
			}
			uint64_t now = telemetry_now_ns();
			if (progress_cb && (!next_started || now - last_cb_ns > 150000000ULL)) {
				telem_out->disk_read_ns     = fc.disk_read_ns;
				telem_out->disk_read_bg_ns  = fast_chd_get_bg_read_ns(&fc);
				telem_out->zstd_arm_ns      = fc.arm_decode_ns;
				telem_out->disk_write_bg_ns = completed_write_bg_ns + ext_writer_get_bg_write_ns(&ew);
				progress_cb("EXTRACTING", meta[cur].h_base + meta[cur].B,
				            hdr->hunkcount, telem_out, progress_userdata);
				last_cb_ns = now;
			}
		}

		// Write decoded CD frames from vbuf[cur] to active .bin/.iso file(s)
		size_t n_frames = meta[cur].batch_bytes / CD_FRAME_SIZE;
		for (size_t fi = 0; fi < n_frames && cur_track < num_tracks; fi++) {
			const uint8_t *frame = vbuf[cur] + fi * CD_FRAME_SIZE;
			const chd_track_info_t *tr = &tracks[cur_track];

			if (track_frame < (uint64_t)tr->frames) {
				const uint8_t *out_ptr = frame;
				size_t         out_len = tr->sector_size;
				if (eff_fmt == EXTRACT_FMT_ISO) {
					out_ptr = frame + tr->iso_offset;
					out_len = 2048U;
				} else if (tr->is_audio) {
					chd_byteswap_cdda_sector(swap_sec, frame);
					out_ptr = swap_sec;
					out_len = 2352U;
				}
				if (ext_writer_append(&ew, out_ptr, out_len, &telem_out->disk_write_ns) != 0) {
					snprintf(errbuf, errlen, "Disk write failed: %s", strerror(errno));
					goto cleanup;
				}
				total_written += out_len;
			}

			track_frame++;
			if (track_frame >= (uint64_t)tr->frames + (uint64_t)tr->pad_frames) {
				cur_track++;
				track_frame = 0;
				if (eff_fmt == EXTRACT_FMT_CUE_SPLIT && cur_track < num_tracks) {
					// Finish & fsync current track's .bin.tmp and open next track's .bin.tmp
					if (ext_writer_finish(&ew, &telem_out->disk_write_ns,
					                      &telem_out->disk_sync_ns,
					                      &completed_write_bg_ns) != 0) {
						snprintf(errbuf, errlen, "Failed syncing track %d output: %s",
						         tracks[cur_track - 1].track_num, strerror(errno));
						goto cleanup;
					}
					telem_out->disk_write_bg_ns = completed_write_bg_ns;
					int nfd = create_unique_tmp_fd(data_final[cur_track],
					                               data_tmp[cur_track], CUE_PATH_MAX);
					if (nfd < 0) {
						snprintf(errbuf, errlen, "Cannot create temp track file: %s", strerror(errno));
						goto cleanup;
					}
					created_files = cur_track + 1;
					if (ext_writer_open_fd(&ew, nfd) != 0) {
						close(nfd);
						snprintf(errbuf, errlen, "Cannot restart async writer for track %d",
						         tracks[cur_track].track_num);
						goto cleanup;
					}
				}
			}
		}

		if (!next_started) break;

		// Core 0 joins Core 1 work-stealing loop to finish Batch N+1
		if (fast_chd_decode_finish(&fc, errbuf, errlen) != 0) {
			goto cleanup;
		}
		cur = next_slot;
	}

	// Collect final FPGA SHA-1 + verify 4x HW CRC-16 + finalize full-disc rawsha1
	uint8_t actual_rawsha1[20];
	if (use_hw_sha1) {
		if (sha_pipe_collect(&sp, accel, telem_out, errbuf, errlen) != 0) {
			goto cleanup;
		}
		int used = 0;
		if (accel_sha1_final(accel, actual_rawsha1, &used) != 0) {
			snprintf(errbuf, errlen, "FPGA HW SHA-1 final failed");
			goto cleanup;
		}
		telem_out->fpga_sha1_ns += accel->last_hw_wait_ns;
		telem_out->fpga_wait_ns += accel->last_hw_wait_ns;
	} else {
		sha1_final(&sha, actual_rawsha1);
	}

	// Flush & fsync last open data file
	if (ext_writer_finish(&ew, &telem_out->disk_write_ns,
	                      &telem_out->disk_sync_ns,
	                      &completed_write_bg_ns) != 0) {
		snprintf(errbuf, errlen, "Failed flushing extracted output: %s", strerror(errno));
		goto cleanup;
	}
	telem_out->disk_write_bg_ns = completed_write_bg_ns;

	if (created_files != num_data_files) {
		snprintf(errbuf, errlen, "Extraction incomplete: created %d of %d expected track files",
		         created_files, num_data_files);
		goto cleanup;
	}

	// Verify full-disc rawsha1 BEFORE writing .cue or committing any temp file!
	if (memcmp(actual_rawsha1, target_rawsha1, 20) != 0) {
		snprintf(errbuf, errlen, "Extraction SHA-1 verification failed (corrupt CHD)");
		goto cleanup;
	}

	if (check_cancelled(opts->cancel_cb, opts->cancel_userdata)) {
		ret = EXTRACT_CANCELLED;
		goto cleanup;
	}

	// Generate & fsync .cue sheet for BIN+CUE modes
	if (eff_fmt != EXTRACT_FMT_ISO) {
		int cfd = create_unique_tmp_fd(primary_final, cue_tmp, sizeof(cue_tmp));
		if (cfd < 0) {
			snprintf(errbuf, errlen, "Cannot create temp CUE sheet: %s", strerror(errno));
			goto cleanup;
		}
		cue_tmp_created = 1;
		FILE *cfp = fdopen(cfd, "wb");
		if (!cfp) {
			close(cfd);
			snprintf(errbuf, errlen, "fdopen failed for CUE sheet");
			goto cleanup;
		}

		if (eff_fmt == EXTRACT_FMT_CUE_SINGLE) {
			fprintf(cfp, "FILE \"%s\" BINARY\r\n", bin_rel[0]);
			uint64_t cursor = 0;
			for (int i = 0; i < num_tracks; i++) {
				const chd_track_info_t *tr = &tracks[i];
				char msf0[16], msf1[16];
				fprintf(cfp, "  TRACK %02d %s\r\n", tr->track_num, tr->cue_type);
				if (tr->pregap > 0 && tr->pregap_in_file) {
					format_msf((uint32_t)cursor, msf0);
					format_msf((uint32_t)(cursor + (uint64_t)tr->pregap), msf1);
					fprintf(cfp, "    INDEX 00 %s\r\n", msf0);
					fprintf(cfp, "    INDEX 01 %s\r\n", msf1);
				} else {
					if (tr->pregap > 0) {
						format_msf(tr->pregap, msf0);
						fprintf(cfp, "    PREGAP %s\r\n", msf0);
					}
					format_msf((uint32_t)cursor, msf1);
					fprintf(cfp, "    INDEX 01 %s\r\n", msf1);
				}
				if (tr->postgap > 0) {
					format_msf(tr->postgap, msf0);
					fprintf(cfp, "    POSTGAP %s\r\n", msf0);
				}
				cursor += (uint64_t)tr->frames;
			}
		} else {
			// Split Redump style: one FILE per track
			for (int i = 0; i < num_tracks; i++) {
				const chd_track_info_t *tr = &tracks[i];
				char msf0[16];
				fprintf(cfp, "FILE \"%s\" BINARY\r\n", bin_rel[i]);
				fprintf(cfp, "  TRACK %02d %s\r\n", tr->track_num, tr->cue_type);
				if (tr->pregap > 0 && tr->pregap_in_file) {
					format_msf(tr->pregap, msf0);
					fprintf(cfp, "    INDEX 00 00:00:00\r\n");
					fprintf(cfp, "    INDEX 01 %s\r\n", msf0);
				} else {
					if (tr->pregap > 0) {
						format_msf(tr->pregap, msf0);
						fprintf(cfp, "    PREGAP %s\r\n", msf0);
					}
					fprintf(cfp, "    INDEX 01 00:00:00\r\n");
				}
				if (tr->postgap > 0) {
					format_msf(tr->postgap, msf0);
					fprintf(cfp, "    POSTGAP %s\r\n", msf0);
				}
			}
		}

		if (fflush(cfp) != 0 || ferror(cfp) || fsync(fileno(cfp)) != 0) {
			fclose(cfp);
			snprintf(errbuf, errlen, "Failed writing CUE sheet: %s", strerror(errno));
			goto cleanup;
		}
		fclose(cfp);
	}

	// Atomically commit all temp data files, then .cue last!
	for (int f = 0; f < created_files; f++) {
		int crc = commit_tmp_file(data_tmp[f], data_final[f], opts->overwrite, errbuf, errlen);
		if (crc != 0) {
			if (crc == 1) ret = EXTRACT_SKIPPED_EXISTS;
			goto cleanup;
		}
		data_tmp[f][0] = '\0';
		committed_files = f + 1;
	}
	if (cue_tmp_created) {
		int crc = commit_tmp_file(cue_tmp, primary_final, opts->overwrite, errbuf, errlen);
		if (crc != 0) {
			if (crc == 1) ret = EXTRACT_SKIPPED_EXISTS;
			goto cleanup;
		}
		cue_tmp[0] = '\0';
		cue_tmp_created = 0;
	}
	fsync_dir_path(chd_dir);

	// Update final telemetry (lock-safe read before closing CHD reader thread)
	telem_out->is_extract       = 1;
	telem_out->raw_bytes_in     = fc.file_size;
	telem_out->disk_read_ns     = fc.disk_read_ns;
	telem_out->disk_read_bg_ns  = fast_chd_get_bg_read_ns(&fc);
	telem_out->zstd_arm_ns      = fc.arm_decode_ns;
	telem_out->chd_bytes_out    = total_written;
	telem_out->hunks_cdzs       = 0;
	telem_out->hunks_cdfl       = 0;
	telem_out->hunks_self       = 0;
	telem_out->hunks_none       = 0;
	if (hdr->version == 5 && hdr->rawmap != NULL && hdr->mapentrybytes == 12) {
		for (uint32_t hi = 0; hi < hdr->hunkcount; hi++) {
			uint8_t ctype = hdr->rawmap[(size_t)hi * 12U];
			if (ctype < 4U) {
				uint32_t codec = hdr->compression[ctype];
				if (codec == CHD_CODEC_CD_FLAC) telem_out->hunks_cdfl++;
				else                            telem_out->hunks_cdzs++;
			} else if (ctype == 5U /* COMPRESSION_SELF */) {
				telem_out->hunks_self++;
			} else {
				telem_out->hunks_none++;
			}
		}
	} else {
		telem_out->hunks_cdzs = hdr->hunkcount;
	}
	telem_out->end_ns           = telemetry_now_ns();

	if (progress_cb) {
		progress_cb("EXTRACTING", hdr->hunkcount, hdr->hunkcount, telem_out, progress_userdata);
	}

	// Close CHD handles BEFORE optional --delete-chd
	free(vbuf[0]); vbuf[0] = NULL;
	free(vbuf[1]); vbuf[1] = NULL;
	fast_chd_close(&fc);

	// ONLY delete source .chd after full verified rawsha1 match & atomic commit!
	if (opts->delete_chd) {
		struct stat cst;
		if (lstat(chd_path, &cst) == 0 && S_ISREG(cst.st_mode)) {
			if (unlink(chd_path) == 0) {
				fsync_dir_path(chd_dir);
			}
		}
	}

	if (ew_alloc_ok) ext_writer_free(&ew);
	free(data_final);
	free(data_tmp);
	free(bin_rel);
	return EXTRACT_OK;

cleanup:
	fast_chd_decode_abort(&fc);
	if (sp.inflight) {
		accel_sha1_update_collect_crc(accel, 0, 0, NULL, NULL);
	}
	if (ew_alloc_ok) {
		ext_writer_abort(&ew);
		ext_writer_free(&ew);
	}
	if (data_tmp) {
		for (int f = 0; f < created_files; f++) {
			if (data_tmp[f][0] != '\0') unlink(data_tmp[f]);
		}
	}
	// Roll back any newly committed split tracks if a non-overwrite commit failed mid-way
	if (!opts->overwrite && data_final) {
		for (int f = 0; f < committed_files; f++) {
			unlink(data_final[f]);
		}
	}
	if (cue_tmp_created && cue_tmp[0] != '\0') {
		unlink(cue_tmp);
	}
	if (created_files > 0 || cue_tmp_created) {
		fsync_dir_path(chd_dir);
	}
	free(vbuf[0]);
	free(vbuf[1]);
	fast_chd_close(&fc);
	free(data_final);
	free(data_tmp);
	free(bin_rel);
	return ret;
}
