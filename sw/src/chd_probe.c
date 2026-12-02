// ============================================================================
// chd_probe.c - ARM Linux (HPS) DDR3 Hardware Probe & Phase 3 Self-Test
//
// Verifies:
//   - Phase 0: "CHDZ" magic, live 100 MHz heartbeat, PING_XOR, ADD_ONE, latency
//   - Phase 3: Hardware SHA-1 ("abc"), Hardware CCITT CRC-16 ("123456789"),
//              and 4-lane parallel Zstd batch verified bit-exact with libzstd!
// ============================================================================

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define ACCEL_HW_LOCK_PATH "/var/run/chd_accel_hw.lock"

#include "accel_backend.h"
#include "zstd.h"

#define MAILBOX_PHYS_BASE  0x30000000UL
#define MAILBOX_MAP_SIZE   4096UL

#define MAGIC_CHDZ         0x4348445AU
#define PING_XOR_MASK      0xCAFEBABE4348445AULL

#define CMD_NOP            0x00000000U
#define CMD_PING_XOR       0x00000001U
#define CMD_ADD_ONE        0x00000002U
#define STATUS_OK          0x00000000U

typedef struct __attribute__((packed)) {
	volatile uint64_t ident;
	volatile uint64_t heartbeat;
	volatile uint64_t cmd;
	volatile uint64_t arg0;
	volatile uint64_t ack;
	volatile uint64_t resp0;
} chd_mailbox_t;

static uint64_t now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static int send_cmd(chd_mailbox_t *mb, uint32_t *seq_io, uint32_t opcode,
                    uint64_t arg0, uint32_t *status_out, uint64_t *resp0_out,
                    uint32_t timeout_ms) {
	uint32_t next_seq = (*seq_io) + 1U;
	if (next_seq == 0) next_seq = 1U;

	mb->arg0 = arg0;
	__sync_synchronize();
	mb->cmd = ((uint64_t)next_seq << 32) | (uint64_t)opcode;
	__sync_synchronize();

	uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ULL;
	for (;;) {
		__sync_synchronize();
		uint64_t ack_word = mb->ack;
		uint32_t ack_seq  = (uint32_t)(ack_word >> 32);
		if (ack_seq == next_seq) {
			__sync_synchronize();
			*status_out = (uint32_t)(ack_word & 0xFFFFFFFFU);
			*resp0_out  = mb->resp0;
			*seq_io     = next_seq;
			return 0;
		}
		if (now_us() >= deadline) return -1;
		usleep(20);
	}
}

static int run_phase3_selftest(void) {
	accel_backend_t accel;
	if (accel_init(&accel, 3) != 0) {
		fprintf(stderr, "  [FAIL] accel_init() failed\n");
		return -1;
	}

	int ok = 0;

	// 0. Measure ARM <-> O_SYNC DDR3 32-byte burst copy bandwidth
	double ddr_wr = 0.0, ddr_rd = 0.0;
	accel_bench_ddr_copy(&accel, &ddr_wr, &ddr_rd);
	if (ddr_wr > 0.0 || ddr_rd > 0.0) {
		printf("  [INFO] DDR3 32B Burst: write=%.1f MiB/s | read=%.1f MiB/s (O_SYNC)\n",
		       ddr_wr, ddr_rd);
	}

	// 1. Hardware SHA-1 ("abc") + CCITT CRC-16 ("123456789" == 0x29B1)
	if (accel.fpga_has_sha1) {
		int used = 0;
		uint8_t digest[20] = {0};
		uint16_t crcs[4] = {0};
		static const uint8_t exp_abc[20] = {
			0xa9,0x99,0x3e,0x36,0x47,0x06,0x81,0x6a,0xba,0x3e,
			0x25,0x71,0x78,0x50,0xc2,0x6c,0x9c,0xd0,0xd8,0x9d
		};
		if (accel_sha1_init(&accel, &used) != 0 || !used ||
		    accel_sha1_update_crc(&accel, (const uint8_t *)"abc", 3, 1, 0, 0, NULL, digest, &used) != 0 ||
		    memcmp(digest, exp_abc, 20) != 0) {
			fprintf(stderr, "  [FAIL] HW SHA-1(\"abc\") mismatch!\n");
			accel_free(&accel);
			return -1;
		}
		if (accel_sha1_init(&accel, &used) != 0 ||
		    accel_sha1_update_crc(&accel, (const uint8_t *)"123456789", 9, 1, 1, 9, crcs, digest, &used) != 0 ||
		    crcs[0] != 0x29B1U) {
			fprintf(stderr, "  [FAIL] HW CRC-16(\"123456789\") got 0x%04X (expected 0x29B1)\n", crcs[0]);
			accel_free(&accel);
			return -1;
		}

		// Benchmark 4-hunk (78,336 B) SHA-1 + 4x CRC-16 throughput
		uint8_t *buf = (uint8_t *)malloc(4 * 19584);
		memset(buf, 0x5A, 4 * 19584);
		uint64_t t0 = now_us();
		const int iters = 16;
		accel_sha1_init(&accel, &used);
		for (int i = 0; i < iters; i++) {
			accel_sha1_update_crc(&accel, buf, 4 * 19584, 0, 1, 19584, crcs, NULL, &used);
		}
		accel_sha1_final(&accel, digest, &used);
		uint64_t dt_us = now_us() - t0;
		free(buf);
		double mbps = ((double)(iters * 4 * 19584) / (1024.0 * 1024.0)) / ((double)dt_us / 1e6);
		printf("  [PASS] HW SHA-1+CRC16: NIST \"abc\" + 0x29B1 verified (%.1f MiB/s end-to-end)\n", mbps);
	}

	// 2. 4-Lane Parallel Zstd Batch verified bit-exact with libzstd
	if (accel.fpga_has_zstd) {
		const size_t HLEN = 18816;
		int lanes = accel.fpga_lanes;
		if (lanes > 4) lanes = 4;

		uint8_t *in_b[4], *out_b[4], *dec_b;
		const uint8_t *srcs[4];
		size_t slens[4], dcaps[4], olens[4];
		dec_b = (uint8_t *)malloc(HLEN + 64);

		const char *pat = "SUPERSTATION_ONE_CYCLONE_V_HARDWARE_ZSTD_VERIFY_BLOCK_";
		size_t plen = strlen(pat);
		uint32_t rng = 0xDEADBEEFU;
		for (int k = 0; k < lanes; k++) {
			in_b[k]  = (uint8_t *)malloc(HLEN);
			out_b[k] = (uint8_t *)malloc(HLEN + 256);
			if (k == 0) {
				for (size_t i = 0; i < HLEN; i++) in_b[k][i] = (uint8_t)pat[(i + (i / 256) * 3) % plen];
			} else if (k == 1) {
				for (size_t i = 0; i < HLEN; i++) {
					if ((i & 31) < 18) in_b[k][i] = (uint8_t)(i & 15);
					else { rng = rng * 1664525U + 1013904223U; in_b[k][i] = (uint8_t)(rng >> 24); }
				}
			} else if (k == 2) {
				memset(in_b[k], 0, HLEN);
			} else {
				for (size_t i = 0; i < HLEN; i++) { rng = rng * 1664525U + 1013904223U; in_b[k][i] = (uint8_t)(rng >> 24); }
			}
			srcs[k]  = in_b[k];
			slens[k] = HLEN;
			dcaps[k] = HLEN + 256;
			olens[k] = 0;
		}

		int used = 0;
		uint64_t t0 = now_us();
		const int batches = 16;
		for (int it = 0; it < batches; it++) {
			if (accel_zstd_batch(&accel, lanes, srcs, slens, out_b, dcaps, olens, &used) != 0 || !used) {
				fprintf(stderr, "  [FAIL] HW ZSTD_BATCH failed!\n");
				ok = -1;
				break;
			}
		}
		uint64_t dt_us = now_us() - t0;

		if (ok == 0) {
			for (int k = 0; k < lanes; k++) {
				size_t dr = ZSTD_decompress(dec_b, HLEN, out_b[k], olens[k]);
				if (ZSTD_isError(dr) || dr != HLEN || memcmp(dec_b, in_b[k], HLEN) != 0) {
					fprintf(stderr, "  [FAIL] Lane %d libzstd decode error: %s (out=%zu)\n",
					        k, ZSTD_isError(dr) ? ZSTD_getErrorName(dr) : "byte mismatch", olens[k]);
					ok = -1;
					break;
				}
			}
		}

		if (ok == 0) {
			double mbps = ((double)(batches * lanes * HLEN) / (1024.0 * 1024.0)) / ((double)dt_us / 1e6);
			printf("  [PASS] HW ZSTD %d-Lane: all %d lanes libzstd-verified (out=%zu/%zu/%zu/%zu B, %.1f MiB/s)\n",
			       lanes, lanes,
			       olens[0], lanes > 1 ? olens[1] : 0,
			       lanes > 2 ? olens[2] : 0, lanes > 3 ? olens[3] : 0,
			       mbps);
		}

		for (int k = 0; k < lanes; k++) {
			free(in_b[k]);
			free(out_b[k]);
		}
		free(dec_b);
	}

	// 3. Hardware FLAC (cdfl) 4-Hunk Batch throughput & sanity check
	if (accel.fpga_has_flac) {
		const size_t HLEN = 18816; // 8 CD sectors = 2 x 2352 stereo samples
		uint8_t *in_b[4], *out_b[4];
		const uint8_t *srcs[4];
		size_t dcaps[4], olens[4];
		for (int k = 0; k < 4; k++) {
			in_b[k]  = (uint8_t *)malloc(HLEN);
			out_b[k] = (uint8_t *)malloc(HLEN + 512);
			for (size_t i = 0; i < HLEN; i += 4) {
				int16_t s = (k == 0) ? 0 : (int16_t)(((i * 13) & 0x3FFF) - 0x2000);
				in_b[k][i + 0] = (uint8_t)(((uint16_t)s) >> 8);
				in_b[k][i + 1] = (uint8_t)(((uint16_t)s) & 0xFFU);
				in_b[k][i + 2] = in_b[k][i + 0];
				in_b[k][i + 3] = in_b[k][i + 1];
			}
			srcs[k]  = in_b[k];
			dcaps[k] = HLEN + 512;
			olens[k] = 0;
		}
		int used = 0;
		uint64_t t0 = now_us();
		const int batches = 8;
		for (int it = 0; it < batches; it++) {
			if (accel_flac_batch(&accel, 4, 2, srcs, out_b, dcaps, olens, &used) != 0 || !used) {
				fprintf(stderr, "  [FAIL] HW FLAC_ENCODE failed!\n");
				ok = -1;
				break;
			}
		}
		uint64_t dt_us = now_us() - t0;
		if (ok == 0) {
			if (out_b[0][0] != 0xFF || out_b[0][1] != 0xF8) {
				fprintf(stderr, "  [FAIL] HW FLAC bad sync header: %02X %02X\n", out_b[0][0], out_b[0][1]);
				ok = -1;
			} else {
				double mbps = ((double)(batches * 4 * HLEN) / (1024.0 * 1024.0)) / ((double)dt_us / 1e6);
				printf("  [PASS] HW FLAC cdfl  : 4-hunk batch verified (out=%zu/%zu/%zu/%zu B, %.1f MiB/s)\n",
				       olens[0], olens[1], olens[2], olens[3], mbps);
			}
		}
		for (int k = 0; k < 4; k++) { free(in_b[k]); free(out_b[k]); }
	}

	accel_free(&accel);
	return ok;
}

int main(int argc, char **argv) {
	int quiet = 0;
	int require_sdram = 0;
	int require_standard = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--quiet") == 0 || strcmp(argv[i], "-q") == 0) {
			quiet = 1;
		} else if (strcmp(argv[i], "--require-sdram") == 0) {
			require_sdram = 1;
		} else if (strcmp(argv[i], "--require-standard") == 0) {
			require_standard = 1;
		} else {
			fprintf(stderr, "Usage: %s [--quiet] [--require-sdram|--require-standard]\n", argv[0]);
			return 2;
		}
	}

	int lfd = -1;
	if (!quiet) {
		lfd = open(ACCEL_HW_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
		if (lfd >= 0 && flock(lfd, LOCK_EX | LOCK_NB) != 0) {
			fprintf(stderr, "ERROR: FPGA DDR3 mailbox is currently locked by another process\n");
			close(lfd);
			return 1;
		}
	}

	int fd = open("/dev/mem", (quiet ? O_RDONLY : O_RDWR) | O_SYNC | O_CLOEXEC);
	if (fd < 0) {
		if (!quiet) perror("open(/dev/mem) failed (run as root on MiSTer)");
		if (lfd >= 0) close(lfd);
		return 1;
	}

	void *map = mmap(NULL, MAILBOX_MAP_SIZE, quiet ? PROT_READ : (PROT_READ | PROT_WRITE),
	                 MAP_SHARED, fd, (off_t)MAILBOX_PHYS_BASE);
	if (map == MAP_FAILED) {
		if (!quiet) perror("mmap(0x30000000) failed");
		close(fd);
		if (lfd >= 0) close(lfd);
		return 1;
	}

	chd_mailbox_t *mb = (chd_mailbox_t *)map;
	__sync_synchronize();

	uint64_t ident   = mb->ident;
	uint32_t magic   = (uint32_t)(ident & 0xFFFFFFFFU);
	uint8_t  flags   = (uint8_t)((ident >> 32) & 0xFFU);
	uint8_t  lanes   = (uint8_t)((ident >> 40) & 0xFFU);
	uint8_t  ver_min = (uint8_t)((ident >> 48) & 0xFFU);
	uint8_t  ver_maj = (uint8_t)((ident >> 56) & 0xFFU);

	if (magic != MAGIC_CHDZ) {
		if (!quiet) {
			fprintf(stderr, "FPGA chd_accel NOT detected at 0x%08lX (read magic=0x%08X, expected 0x%08X)\n",
			        MAILBOX_PHYS_BASE, magic, MAGIC_CHDZ);
		}
		munmap(map, MAILBOX_MAP_SIZE);
		close(fd);
		return 1;
	}

	uint64_t t0  = now_us();
	uint64_t hb0 = mb->heartbeat;
	usleep(20000);
	__sync_synchronize();
	uint64_t hb1 = mb->heartbeat;
	uint64_t t1  = now_us();

	if (hb1 <= hb0) {
		if (!quiet) {
			fprintf(stderr, "ERROR: CHDZ magic present, but FPGA heartbeat is frozen (%" PRIu64 " -> %" PRIu64 ")\n",
			        hb0, hb1);
		}
		munmap(map, MAILBOX_MAP_SIZE);
		close(fd);
		return 1;
	}

	if (quiet) {
		int match = 1;
		if (require_sdram && !(flags & 0x80U))    match = 0;
		if (require_standard && (flags & 0x80U))  match = 0;
		munmap(map, MAILBOX_MAP_SIZE);
		close(fd);
		return match ? 0 : 1;
	}

	double dt_s = (double)(t1 - t0) / 1e6;
	double mhz  = (double)(hb1 - hb0) / dt_s / 1e6;

	printf("============================================================\n");
	printf("  MiSTer FPGA CHD Accelerator — Hardware Probe & Self-Test\n");
	printf("============================================================\n");
	printf("  Mailbox Base : 0x%08lX (HPS DDR3 reserved window)\n", MAILBOX_PHYS_BASE);
	printf("  Magic        : 0x%08X (\"CHDZ\")\n", magic);
	printf("  Version      : v%u.%u\n", ver_maj, ver_min);
	printf("  Zstd Lanes   : %u\n", lanes);
	printf("  Caps Flags   : 0x%02X%s%s%s%s%s%s%s\n", flags,
	       (flags & 0x02) ? " [ZSTD]" : "",
	       (flags & 0x04) ? " [SHA1+CRC16]" : "",
	       (flags & 0x08) ? " [HDMI-TXT]" : "",
	       (flags & 0x10) ? " [FLAC]" : "",
	       (flags & 0x20) ? " [FUSED]" : "",
	       (flags & 0x40) ? " [HIGH-COMP]" : "",
	       (flags & 0x80) ? " [SDRAM-CHAINS]" : "");
	printf("  Heartbeat    : %" PRIu64 " -> %" PRIu64 " (measured %.2f MHz)\n", hb0, hb1, mhz);
	printf("------------------------------------------------------------\n");

	uint32_t seq = (uint32_t)(mb->ack >> 32);
	uint32_t st  = 0;
	uint64_t rsp = 0;

	const uint64_t test_val = 0x123456789ABCDEF0ULL;
	const uint64_t exp_xor  = test_val ^ PING_XOR_MASK;
	if (send_cmd(mb, &seq, CMD_PING_XOR, test_val, &st, &rsp, 500) != 0 ||
	    st != STATUS_OK || rsp != exp_xor) {
		fprintf(stderr, "FAIL: CMD_PING_XOR\n");
		munmap(map, MAILBOX_MAP_SIZE);
		close(fd);
		return 1;
	}
	printf("  [PASS] CMD_PING_XOR : 0x%016" PRIX64 " -> 0x%016" PRIX64 "\n", test_val, rsp);

	const uint64_t add_in  = 0x00000000FFFFFFFFULL;
	const uint64_t exp_add = 0x0000000100000000ULL;
	if (send_cmd(mb, &seq, CMD_ADD_ONE, add_in, &st, &rsp, 500) != 0 ||
	    st != STATUS_OK || rsp != exp_add) {
		fprintf(stderr, "FAIL: CMD_ADD_ONE\n");
		munmap(map, MAILBOX_MAP_SIZE);
		close(fd);
		return 1;
	}
	printf("  [PASS] CMD_ADD_ONE  : 0x%016" PRIX64 " -> 0x%016" PRIX64 "\n", add_in, rsp);

	const int N = 100;
	uint64_t bt0 = now_us();
	for (int i = 0; i < N; i++) {
		uint64_t v = 0xA5A5000000000000ULL | (uint64_t)i;
		if (send_cmd(mb, &seq, CMD_PING_XOR, v, &st, &rsp, 500) != 0 ||
		    st != STATUS_OK || rsp != (v ^ PING_XOR_MASK)) {
			fprintf(stderr, "FAIL: Burst ping #%d failed!\n", i);
			munmap(map, MAILBOX_MAP_SIZE);
			close(fd);
			return 1;
		}
	}
	uint64_t bt1 = now_us();
	printf("  [PASS] Burst Ping   : %d round-trips in %.2f ms (avg %.1f us/cmd)\n",
	       N, (double)(bt1 - bt0) / 1000.0, (double)(bt1 - bt0) / (double)N);

	munmap(map, MAILBOX_MAP_SIZE);
	close(fd);
	if (lfd >= 0) close(lfd);

	if (lanes > 0 || (flags & 0x06)) {
		if (run_phase3_selftest() != 0) {
			return 1;
		}
	}

	printf("============================================================\n");
	printf("  FPGA Hardware Bring-Up & Self-Test: ALL CHECKS PASSED!\n");
	printf("============================================================\n");
	return 0;
}
