#define _GNU_SOURCE
#include "accel_backend.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ACCEL_HW_LOCK_PATH "/var/run/chd_accel_hw.lock"
#define ACCEL_STD_RBF_PATH "/media/fat/Scripts/.chd_accel/chd_accel.rbf"
#define ACCEL_SD_RBF_PATH  "/media/fat/Scripts/.chd_accel/chd_accel_sdram.rbf"
#define MISTER_CMD_FIFO    "/dev/MiSTer_cmd"

#include "zstd.h"

#define DDR_PHYS_BASE     0x30000000UL
#define DDR_MAP_SIZE      (320UL * 1024UL) // 0x3000_0000 .. 0x3004_FFFF

#define MAGIC_CHDZ        0x4348445AU
#define CAPS_MAILBOX      0x01U
#define CAPS_ZSTD_BATCH   0x02U
#define CAPS_SHA1_CRC16   0x04U
#define CAPS_HDMI_TEXT    0x08U
#define CAPS_FLAC           0x10U
#define CAPS_FUSED_ZSTD_SHA 0x20U
#define CAPS_ZSTD_HIGH_COMP 0x40U
#define CAPS_SDRAM_CHAINS   0x80U

#define CMD_NOP           0x00000000U
#define CMD_PING_XOR      0x00000001U
#define CMD_ADD_ONE       0x00000002U
#define CMD_ZSTD_BATCH    0x00000010U
#define CMD_ZSTD_SHA_BATCH 0x00000011U
#define CMD_SHA1_INIT     0x00000020U
#define CMD_SHA1_UPDATE   0x00000021U
#define CMD_SHA1_FINAL    0x00000022U
#define CMD_VIDEO_WRITE   0x00000030U
#define CMD_READ_OSD      0x00000031U
#define CMD_WRITE_OSD     0x00000032U
#define CMD_FLAC_ENCODE   0x00000040U

#define OFF_IN_BASE       0x01000UL
#define OFF_OUT_BASE      0x19000UL
#define OFF_SLOT_STEP     0x06000UL // 24 KiB per lane
#define OFF_SHA_BASE      0x31000UL // 80 KiB SHA-1 / CRC-16 buffer
#define OFF_VID_BASE      0x45000UL // 4800 B (600 words) 80x30 HDMI text VRAM buffer

#if defined(__arm__) || defined(__aarch64__)

static uint64_t monotonic_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static uint64_t accel_now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

// High-throughput 32-byte aligned AXI burst copy: ARM RAM -> O_SYNC DDR3
// Uses 8-register ARMv7 `stmia` bursts (4-beat 64-bit AXI bursts) on 4K-aligned
// DDR3 destinations while staying safe for arbitrary ARM source alignment!
static void ddr_copy_to(volatile uint8_t *dst_aligned, const uint8_t *src, size_t len) {
#if defined(__arm__)
	uint8_t *d = (uint8_t *)(void *)dst_aligned;
	const uint8_t *s = src;
	size_t n32 = len >> 5; // 32-byte chunks

	if (n32 > 0) {
		if ((((uintptr_t)s) & 3U) == 0) {
			// Fast path: 4-byte aligned ARM src -> prefetched 32B ldmia + 32B stmia burst!
			size_t cnt = n32;
			__asm__ volatile (
				"1:\n\t"
				"pld   [%[s], #64]\n\t"
				"ldmia %[s]!, {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
				"stmia %[d]!, {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
				"subs  %[cnt], %[cnt], #1\n\t"
				"bne   1b\n\t"
				: [s] "+r" (s), [d] "+r" (d), [cnt] "+r" (cnt)
				:
				: "r2", "r3", "r4", "r5", "r6", "r8", "r10", "ip", "cc", "memory"
			);
		} else {
			// Unaligned ARM src -> stage 32B on aligned stack then 32B stmia burst
			uint32_t tmp[8];
			for (size_t i = 0; i < n32; i++) {
				memcpy(tmp, s, 32);
				const uint32_t *tp = tmp;
				__asm__ volatile (
					"ldmia %[tp], {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
					"stmia %[d]!, {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
					: [d] "+r" (d)
					: [tp] "r" (tp)
					: "r2", "r3", "r4", "r5", "r6", "r8", "r10", "ip", "memory"
				);
				s += 32;
			}
		}
	}

	size_t rem_bytes = len & 31U;
	volatile uint32_t *d32 = (volatile uint32_t *)(void *)d;
	size_t full_words = rem_bytes >> 2;
	for (size_t i = 0; i < full_words; i++) {
		uint32_t v;
		memcpy(&v, s + (i << 2), 4);
		d32[i] = v;
	}
	size_t tail_rem = rem_bytes & 3U;
	if (tail_rem) {
		uint32_t tail = 0;
		memcpy(&tail, s + (full_words << 2), tail_rem);
		d32[full_words] = tail;
	}
#else
	volatile uint32_t *d32 = (volatile uint32_t *)(void *)dst_aligned;
	size_t full_words = len >> 2;
	for (size_t i = 0; i < full_words; i++) {
		uint32_t v;
		memcpy(&v, src + (i << 2), 4);
		d32[i] = v;
	}
	size_t rem = len & 3U;
	if (rem) {
		uint32_t tail = 0;
		memcpy(&tail, src + (full_words << 2), rem);
		d32[full_words] = tail;
	}
#endif
}

// High-throughput 32-byte aligned AXI burst copy: O_SYNC DDR3 -> ARM RAM
// Uses 8-register ARMv7 `ldmia` bursts (turns 8 slow 4B Device reads into 1 32B AXI burst!)
static void ddr_copy_from(uint8_t *dst, const volatile uint8_t *src_aligned, size_t len) {
#if defined(__arm__)
	const uint8_t *s = (const uint8_t *)(const void *)src_aligned;
	uint8_t *d = dst;
	size_t n32 = len >> 5;

	if (n32 > 0) {
		if ((((uintptr_t)d) & 3U) == 0) {
			size_t cnt = n32;
			__asm__ volatile (
				"1:\n\t"
				"ldmia %[s]!, {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
				"stmia %[d]!, {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
				"subs  %[cnt], %[cnt], #1\n\t"
				"bne   1b\n\t"
				: [s] "+r" (s), [d] "+r" (d), [cnt] "+r" (cnt)
				:
				: "r2", "r3", "r4", "r5", "r6", "r8", "r10", "ip", "cc", "memory"
			);
		} else {
			// Unaligned ARM dst (e.g. cdzs_dst + 3 header bytes!):
			// burst-read 32B from DDR3 into aligned stack, then fast ARM RAM memcpy!
			uint32_t tmp[8];
			for (size_t i = 0; i < n32; i++) {
				uint32_t *tp = tmp;
				__asm__ volatile (
					"ldmia %[s]!, {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
					"stmia %[tp], {r2, r3, r4, r5, r6, r8, r10, ip}\n\t"
					: [s] "+r" (s)
					: [tp] "r" (tp)
					: "r2", "r3", "r4", "r5", "r6", "r8", "r10", "ip", "memory"
				);
				memcpy(d, tmp, 32);
				d += 32;
			}
		}
	}

	size_t rem_bytes = len & 31U;
	const volatile uint32_t *s32 = (const volatile uint32_t *)(const void *)s;
	size_t full_words = rem_bytes >> 2;
	for (size_t i = 0; i < full_words; i++) {
		uint32_t v = s32[i];
		memcpy(d + (i << 2), &v, 4);
	}
	size_t tail_rem = rem_bytes & 3U;
	if (tail_rem) {
		uint32_t tail = s32[full_words];
		memcpy(d + (full_words << 2), &tail, tail_rem);
	}
#else
	const volatile uint32_t *s32 = (const volatile uint32_t *)(const void *)src_aligned;
	size_t full_words = len >> 2;
	for (size_t i = 0; i < full_words; i++) {
		uint32_t v = s32[i];
		memcpy(dst + (i << 2), &v, 4);
	}
	size_t rem = len & 3U;
	if (rem) {
		uint32_t tail = s32[full_words];
		memcpy(dst + (full_words << 2), &tail, rem);
	}
#endif
}

static uint32_t fpga_ring_doorbell(accel_backend_t *b,
                                   uint32_t opcode,
                                   uint64_t arg0,
                                   uint64_t arg1) {
	volatile uint64_t *w = (volatile uint64_t *)(void *)b->ddr_map;

	uint32_t seq = ++b->cmd_seq;
	if (seq == 0) seq = ++b->cmd_seq;

	w[3] = arg0;
	w[9] = arg1;
	__sync_synchronize();
	w[2] = (((uint64_t)seq) << 32) | (uint64_t)opcode;
	__sync_synchronize();
	return seq;
}

static int fpga_wait_seq(accel_backend_t *b, uint32_t seq, uint64_t *resp_out) {
	volatile uint64_t *w = (volatile uint64_t *)(void *)b->ddr_map;

	uint64_t t0 = monotonic_us();
	uint32_t spins = 0;
	for (;;) {
		__sync_synchronize();
		uint64_t ack_word = w[4];
		uint32_t ack_seq  = (uint32_t)(ack_word >> 32);
		if (ack_seq == seq) {
			uint32_t status = (uint32_t)(ack_word & 0xFFFFFFFFU);
			if (resp_out) *resp_out = w[5];
			return (status == 0) ? 0 : -1;
		}
		spins++;
		if ((spins & 0x3FFFU) == 0) {
			if (monotonic_us() - t0 > 2000000ULL) {
				b->fpga_has_zstd      = 0;
				b->fpga_has_sha1      = 0;
				b->fpga_has_fused     = 0;
				b->fpga_has_flac      = 0;
				b->fpga_has_high_comp = 0;
				return -1;
			}
		}
	}
}

static int fpga_exec_cmd(accel_backend_t *b,
                         uint32_t opcode,
                         uint64_t arg0,
                         uint64_t arg1,
                         uint64_t *resp_out) {
	uint32_t seq = fpga_ring_doorbell(b, opcode, arg0, arg1);
	return fpga_wait_seq(b, seq, resp_out);
}

static void fpga_read_digest(const accel_backend_t *b, uint8_t digest_out[20]) {
	const volatile uint64_t *w = (const volatile uint64_t *)(const void *)b->ddr_map;
	__sync_synchronize();
	uint64_t d0 = w[6];
	uint64_t d1 = w[7];
	uint64_t d2 = w[8];
	uint32_t h[5] = {
		(uint32_t)(d0 >> 32), (uint32_t)(d0 & 0xFFFFFFFFU),
		(uint32_t)(d1 >> 32), (uint32_t)(d1 & 0xFFFFFFFFU),
		(uint32_t)(d2 >> 32)
	};
	for (int i = 0; i < 5; i++) {
		digest_out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
		digest_out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
		digest_out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
		digest_out[i * 4 + 3] = (uint8_t)(h[i]);
	}
}

static void probe_and_map_fpga(accel_backend_t *b) {
	// Acquire kernel-level exclusive lock on the physical DDR3 mailbox so no two
	// processes (e.g. watcher daemon vs SSH CLI vs chd_probe) can collide at 0x30000000.
	int lfd = open(ACCEL_HW_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (lfd >= 0) {
		if (flock(lfd, LOCK_EX | LOCK_NB) != 0) {
			close(lfd);
			return;
		}
	}

	int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
	if (fd < 0) {
		if (lfd >= 0) close(lfd);
		return;
	}

	void *map = mmap(NULL, DDR_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)DDR_PHYS_BASE);
	if (map == MAP_FAILED) {
		close(fd);
		if (lfd >= 0) close(lfd);
		return;
	}

	const volatile uint64_t *w = (const volatile uint64_t *)map;
	__sync_synchronize();
	uint64_t ident = w[0];
	uint32_t magic = (uint32_t)(ident & 0xFFFFFFFFU);
	if (magic == MAGIC_CHDZ) {
		uint64_t hb0 = w[1];
		usleep(2000);
		__sync_synchronize();
		uint64_t hb1 = w[1];
		if (hb1 > hb0) {
			b->fpga_detected = 1;
			b->fpga_flags    = (uint8_t)((ident >> 32) & 0xFFU);
			b->fpga_lanes    = (uint8_t)((ident >> 40) & 0xFFU);
			b->fpga_ver_min  = (uint8_t)((ident >> 48) & 0xFFU);
			b->fpga_ver_maj  = (uint8_t)((ident >> 56) & 0xFFU);
			b->lock_fd       = lfd;
			b->mem_fd        = fd;
			b->ddr_map       = (volatile uint8_t *)map;
			b->cmd_seq       = (uint32_t)(w[4] >> 32);
			b->last_hb       = hb1;

			if (b->fpga_flags & CAPS_HDMI_TEXT) {
				b->fpga_has_video = 1;
			}
			accel_set_force_sw(b, b->force_sw);
			return;
		}
	}

	munmap(map, DDR_MAP_SIZE);
	close(fd);
	if (lfd >= 0) close(lfd);
}

#else

static void probe_and_map_fpga(accel_backend_t *b) {
	(void)b;
}

#endif

int accel_init_ex(accel_backend_t *b, int zstd_level, int force_sw) {
	memset(b, 0, sizeof(*b));
	b->lock_fd    = -1;
	b->mem_fd     = -1;
	b->force_sw   = force_sw;
	b->hybrid_mode= 0;
	b->high_comp  = 1; // Default: High Compression (FPGA Custom FSE+Huff+Lazy2 / SW L6)
	if (zstd_level < 1) zstd_level = 6;
	if (zstd_level > 19) zstd_level = 19;
	b->zstd_level = zstd_level;
	b->zstd_cctx  = ZSTD_createCCtx();
	if (!b->zstd_cctx) return -1;

	probe_and_map_fpga(b);
	return 0;
}

int accel_init(accel_backend_t *b, int zstd_level) {
	return accel_init_ex(b, zstd_level, 0);
}

void accel_set_modes(accel_backend_t *b, int force_sw, int hybrid_mode) {
	if (!b) return;
	b->force_sw    = force_sw ? 1 : 0;
	b->hybrid_mode = (!b->force_sw && hybrid_mode) ? 1 : 0;
	if (!b->fpga_detected || b->force_sw) {
		b->fpga_has_zstd         = 0;
		b->fpga_has_sha1         = 0;
		b->fpga_has_flac         = 0;
		b->fpga_has_fused        = 0;
		b->fpga_has_high_comp    = 0;
		b->fpga_has_sdram_chains = 0;
	} else {
		int hw_zstd = (b->fpga_lanes > 0 && (b->fpga_flags & CAPS_ZSTD_BATCH)) ? 1 : 0;
		b->fpga_has_sha1         = (b->fpga_flags & CAPS_SHA1_CRC16) ? 1 : 0;
		b->fpga_has_flac         = (b->fpga_flags & CAPS_FLAC) ? 1 : 0;
		b->fpga_has_sdram_chains = (hw_zstd && (b->fpga_flags & CAPS_SDRAM_CHAINS)) ? 1 : 0;
		// In Hybrid mode, keep FPGA HW SHA-1/CRC16/FLAC active while routing Zstd to dual-core ARM libzstd!
		if (b->hybrid_mode) {
			b->fpga_has_zstd      = 0;
			b->fpga_has_fused     = 0;
			b->fpga_has_high_comp = 0;
		} else {
			b->fpga_has_zstd      = hw_zstd;
			b->fpga_has_fused     = (hw_zstd && b->fpga_has_sha1 &&
			                         (b->fpga_flags & CAPS_FUSED_ZSTD_SHA)) ? 1 : 0;
			b->fpga_has_high_comp = (hw_zstd &&
			                         (b->fpga_flags & CAPS_ZSTD_HIGH_COMP)) ? 1 : 0;
		}
	}
}

void accel_set_force_sw(accel_backend_t *b, int force_sw) {
	if (!b) return;
	accel_set_modes(b, force_sw, b->hybrid_mode);
}

int accel_reload_bitstream(accel_backend_t *b, int want_sdram,
                           char *msg_out, size_t msg_sz) {
	if (msg_out && msg_sz > 0) msg_out[0] = '\0';
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_detected) {
		if (msg_out && msg_sz > 0) snprintf(msg_out, msg_sz, "FPGA not active");
		return -1;
	}
	int have_sdram = (b->fpga_flags & CAPS_SDRAM_CHAINS) ? 1 : 0;
	if (want_sdram == have_sdram) {
		return 0; // Already running the requested .rbf variant!
	}

	const char *rbf_path = want_sdram ? ACCEL_SD_RBF_PATH : ACCEL_STD_RBF_PATH;
	struct stat st;
	if (stat(rbf_path, &st) != 0) {
		if (msg_out && msg_sz > 0) snprintf(msg_out, msg_sz, "Missing %s", rbf_path);
		return -1;
	}

	// Snapshot current 32-bit OSD settings so we can restore them after core reload
	uint32_t saved_osd = 0;
	int have_osd = (accel_read_osd(b, &saved_osd, NULL) == 0);

	// Non-blocking write to /dev/MiSTer_cmd (fails fast if Main_MiSTer is paused in Scripts menu)
	int cfd = open(MISTER_CMD_FIFO, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (cfd < 0) {
		if (msg_out && msg_sz > 0) {
			snprintf(msg_out, msg_sz, "Core reload unavailable (Main_MiSTer paused in Scripts menu)");
		}
		return -1;
	}
	// Clear stale MAGIC_CHDZ before triggering load_core so we never mistake the
	// previous core's live mailbox for the newly loaded bitstream!
	volatile uint64_t *w = (volatile uint64_t *)(void *)b->ddr_map;
	w[0] = 0ULL;
	__sync_synchronize();

	char cmd[256];
	int clen = snprintf(cmd, sizeof(cmd), "load_core %s\n", rbf_path);
	ssize_t wr = write(cfd, cmd, (size_t)clen);
	close(cfd);
	if (wr != clen) {
		if (msg_out && msg_sz > 0) snprintf(msg_out, msg_sz, "Failed writing load_core to /dev/MiSTer_cmd");
		return -1;
	}

	// Wait for FPGA reconfiguration + SDRAM boot BIST + 26 ms head clear (~0.4..5.0s)
	int saved_force_sw = b->force_sw;
	int saved_hybrid   = b->hybrid_mode;
	usleep(450000);
	int ready = 0;
	for (int tries = 0; tries < 50; tries++) {
		__sync_synchronize();
		uint64_t ident = w[0];
		if ((uint32_t)(ident & 0xFFFFFFFFU) == MAGIC_CHDZ) {
			uint64_t hb0 = w[1];
			usleep(5000);
			__sync_synchronize();
			uint64_t hb1 = w[1];
			if (hb1 > hb0) {
				uint8_t flags = (uint8_t)((ident >> 32) & 0xFFU);
				b->fpga_flags   = flags;
				b->fpga_lanes   = (uint8_t)((ident >> 40) & 0xFFU);
				b->fpga_ver_min = (uint8_t)((ident >> 48) & 0xFFU);
				b->fpga_ver_maj = (uint8_t)((ident >> 56) & 0xFFU);
				b->cmd_seq      = (uint32_t)(w[4] >> 32);
				b->last_hb      = hb1;
				b->fpga_has_video = (flags & CAPS_HDMI_TEXT) ? 1 : 0;
				ready = 1;
				break;
			}
		}
		usleep(100000);
	}
	if (!ready) {
		if (msg_out && msg_sz > 0) snprintf(msg_out, msg_sz, "Timed out waiting for %s", rbf_path);
		return -1;
	}

	accel_set_modes(b, saved_force_sw, saved_hybrid);
	if (have_osd) {
		accel_write_osd(b, saved_osd);
	}

	if (want_sdram && !(b->fpga_flags & CAPS_SDRAM_CHAINS)) {
		// SDRAM boot BIST failed (bare board without SDRAM module) -> safely reload standard .rbf!
		if (msg_out && msg_sz > 0) {
			snprintf(msg_out, msg_sz, "No SDRAM module detected (BIST failed); falling back to High (L6)");
		}
		int rfd = open(MISTER_CMD_FIFO, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
		if (rfd >= 0) {
			w[0] = 0ULL;
			__sync_synchronize();
			int rlen = snprintf(cmd, sizeof(cmd), "load_core %s\n", ACCEL_STD_RBF_PATH);
			if (write(rfd, cmd, (size_t)rlen) > 0) { /* best-effort */ }
			close(rfd);
			usleep(500000);
			for (int t = 0; t < 40; t++) {
				__sync_synchronize();
				uint64_t ident = w[0];
				if ((uint32_t)(ident & 0xFFFFFFFFU) == MAGIC_CHDZ) {
					b->fpga_flags = (uint8_t)((ident >> 32) & 0xFFU);
					b->cmd_seq    = (uint32_t)(w[4] >> 32);
					b->last_hb    = w[1];
					break;
				}
				usleep(100000);
			}
			accel_set_modes(b, saved_force_sw, saved_hybrid);
		}
		return -2;
	}

	if (msg_out && msg_sz > 0) {
		snprintf(msg_out, msg_sz, "Loaded %s", want_sdram ? "chd_accel_sdram.rbf (SDRAM 64K chains)" : "chd_accel.rbf (Standard)");
	}
	return 0;
#else
	(void)b; (void)want_sdram;
	if (msg_out && msg_sz > 0) snprintf(msg_out, msg_sz, "Host build (no FPGA)");
	return -1;
#endif
}

typedef struct {
	ZSTD_CCtx             *cctx;
	int                    level;
	int                    start_idx;
	int                    end_idx;
	const uint8_t *const  *srcs;
	const size_t          *src_lens;
	uint8_t *const        *dsts;
	const size_t          *dst_caps;
	size_t                *out_lens;
	int                    err;

	int                    work_ready;
	int                    stop;
	pthread_mutex_t        mu;
	pthread_cond_t         cv_work;
	pthread_cond_t         cv_done;
	pthread_t              tid;
} sw_zstd_worker_t;

static void *sw_zstd_worker_main(void *arg) {
	sw_zstd_worker_t *w = (sw_zstd_worker_t *)arg;
	pthread_mutex_lock(&w->mu);
	for (;;) {
		while (!w->work_ready && !w->stop) {
			pthread_cond_wait(&w->cv_work, &w->mu);
		}
		if (!w->work_ready && w->stop) break;

		int s0 = w->start_idx, s1 = w->end_idx, lvl = w->level;
		const uint8_t *const *srcs = w->srcs;
		const size_t *slens = w->src_lens;
		uint8_t *const *dsts = w->dsts;
		const size_t *dcaps = w->dst_caps;
		size_t *olens = w->out_lens;
		pthread_mutex_unlock(&w->mu);

		int err = 0;
		for (int k = s0; k < s1; k++) {
			size_t ret = ZSTD_compressCCtx(w->cctx, dsts[k], dcaps[k],
			                               srcs[k], slens[k], lvl);
			if (ZSTD_isError(ret)) {
				err = -1;
				break;
			}
			olens[k] = ret;
		}

		pthread_mutex_lock(&w->mu);
		w->err        = err;
		w->work_ready = 0;
		pthread_cond_signal(&w->cv_done);
	}
	pthread_mutex_unlock(&w->mu);
	return NULL;
}

static sw_zstd_worker_t *sw_zstd_worker_get(accel_backend_t *b) {
	if (b->sw_zstd_worker) return (sw_zstd_worker_t *)b->sw_zstd_worker;
	sw_zstd_worker_t *w = (sw_zstd_worker_t *)calloc(1, sizeof(*w));
	if (!w) return NULL;
	w->cctx = ZSTD_createCCtx();
	if (!w->cctx) {
		free(w);
		return NULL;
	}
	pthread_mutex_init(&w->mu, NULL);
	pthread_cond_init(&w->cv_work, NULL);
	pthread_cond_init(&w->cv_done, NULL);
	if (pthread_create(&w->tid, NULL, sw_zstd_worker_main, w) != 0) {
		pthread_cond_destroy(&w->cv_done);
		pthread_cond_destroy(&w->cv_work);
		pthread_mutex_destroy(&w->mu);
		ZSTD_freeCCtx(w->cctx);
		free(w);
		return NULL;
	}
	b->sw_zstd_worker = w;
	return w;
}

void accel_free(accel_backend_t *b) {
	if (!b) return;
	if (b->sw_zstd_worker) {
		sw_zstd_worker_t *w = (sw_zstd_worker_t *)b->sw_zstd_worker;
		pthread_mutex_lock(&w->mu);
		w->stop = 1;
		pthread_cond_signal(&w->cv_work);
		pthread_mutex_unlock(&w->mu);
		pthread_join(w->tid, NULL);
		pthread_cond_destroy(&w->cv_done);
		pthread_cond_destroy(&w->cv_work);
		pthread_mutex_destroy(&w->mu);
		ZSTD_freeCCtx(w->cctx);
		free(w);
		b->sw_zstd_worker = NULL;
	}
	if (b->ddr_map) {
		munmap((void *)b->ddr_map, DDR_MAP_SIZE);
		b->ddr_map = NULL;
	}
	if (b->mem_fd >= 0) {
		close(b->mem_fd);
		b->mem_fd = -1;
	}
	if (b->lock_fd >= 0) {
		close(b->lock_fd);
		b->lock_fd = -1;
	}
	if (b->zstd_cctx) {
		ZSTD_freeCCtx((ZSTD_CCtx *)b->zstd_cctx);
		b->zstd_cctx = NULL;
	}
}

int accel_zstd_batch_submit(accel_backend_t *b,
                            int count,
                            const uint8_t *const srcs[],
                            const size_t src_lens[]) {
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
	if (!b || count <= 0 || count > ACCEL_MAX_LANES) return -1;
#if defined(__arm__) || defined(__aarch64__)
	if (!b->fpga_has_zstd || !b->ddr_map || b->inflight_active || count > (int)b->fpga_lanes) return 0;
	for (int k = 0; k < count; k++) {
		if (src_lens[k] > ACCEL_MAX_ZSTD_IN) return 0;
	}

	uint64_t t0 = accel_now_ns();
	uint64_t arg0 = 0;
	uint64_t mask = 0;
	for (int k = 0; k < count; k++) {
		if (src_lens[k] > 0) {
			ddr_copy_to(b->ddr_map + OFF_IN_BASE + (size_t)k * OFF_SLOT_STEP,
			            srcs[k], src_lens[k]);
		}
		arg0 |= ((uint64_t)(src_lens[k] & 0xFFFFU)) << (k * 16);
		mask |= (1ULL << k);
	}
	if (b->high_comp && b->fpga_has_high_comp) {
		mask |= (1ULL << 4); // v1.8: Huffman literals + lazy matching
	}
	uint64_t t1 = accel_now_ns();

	b->inflight_seq       = fpga_ring_doorbell(b, CMD_ZSTD_BATCH, arg0, mask);
	uint64_t t2 = accel_now_ns();
	b->last_ddr_wr_ns     = t1 - t0;
	b->last_hw_wait_ns    = t2 - t1;
	b->inflight_z_count   = count;
	b->inflight_is_fused  = 0;
	b->inflight_active    = 1;
	return 1;
#else
	(void)b; (void)srcs; (void)src_lens;
	return 0;
#endif
}

int accel_zstd_batch_collect(accel_backend_t *b,
                             uint8_t *const dsts[],
                             const size_t dst_caps[],
                             size_t out_lens[]) {
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->inflight_active) return -1;
	b->inflight_active   = 0;
	b->inflight_is_fused = 0;

	uint64_t t0 = accel_now_ns();
	uint64_t resp = 0;
	if (fpga_wait_seq(b, b->inflight_seq, &resp) != 0) {
		b->last_hw_wait_ns = accel_now_ns() - t0;
		return -1;
	}
	uint64_t t1 = accel_now_ns();
	b->last_hw_wait_ns = t1 - t0;

	for (int k = 0; k < b->inflight_z_count; k++) {
		size_t olen = (size_t)((resp >> (k * 16)) & 0xFFFFU);
		if (olen == 0 || olen > OFF_SLOT_STEP || olen > dst_caps[k]) {
			b->last_ddr_rd_ns = accel_now_ns() - t1;
			return -1;
		}
		ddr_copy_from(dsts[k],
		              b->ddr_map + OFF_OUT_BASE + (size_t)k * OFF_SLOT_STEP,
		              olen);
		out_lens[k] = olen;
	}
	b->last_ddr_rd_ns = accel_now_ns() - t1;
	return 0;
#else
	(void)b; (void)dsts; (void)dst_caps; (void)out_lens;
	return -1;
#endif
}

int accel_zstd_sha_batch_submit(accel_backend_t *b,
                                int sha_count,
                                uint32_t fph,
                                uint8_t zstd_mask,
                                const uint8_t *const raw_base_srcs[],
                                const uint8_t ecc_masks[4]) {
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
	if (sha_count <= 0 || sha_count > ACCEL_MAX_LANES) return -1;
	if (fph != 4U && fph != 8U) return -1;
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_has_fused || !b->ddr_map || b->inflight_active || sha_count > (int)b->fpga_lanes) return 0;

	size_t base_len = (size_t)fph * 2352U;
	uint64_t t0 = accel_now_ns();
	for (int k = 0; k < sha_count; k++) {
		ddr_copy_to(b->ddr_map + OFF_IN_BASE + (size_t)k * OFF_SLOT_STEP,
		            raw_base_srcs[k], base_len);
	}
	uint64_t t1 = accel_now_ns();

	uint64_t arg0 = (uint64_t)(base_len & 0xFFFFU) |
	                ((uint64_t)(sha_count & 0xFU) << 16) |
	                ((uint64_t)(zstd_mask & 0xFU) << 20) |
	                ((uint64_t)(fph & 0xFU) << 24) |
	                ((b->high_comp && b->fpga_has_high_comp) ? (1ULL << 28) : 0ULL);
	uint64_t arg1 = (uint64_t)ecc_masks[0] |
	                ((uint64_t)ecc_masks[1] << 8) |
	                ((uint64_t)ecc_masks[2] << 16) |
	                ((uint64_t)ecc_masks[3] << 24);

	b->inflight_seq       = fpga_ring_doorbell(b, CMD_ZSTD_SHA_BATCH, arg0, arg1);
	uint64_t t2 = accel_now_ns();
	b->last_ddr_wr_ns     = t1 - t0;
	b->last_hw_wait_ns    = t2 - t1;
	b->inflight_sha_count = sha_count;
	b->inflight_zmask     = (uint8_t)(zstd_mask & 0x0FU);
	b->inflight_is_fused  = 1;
	b->inflight_active    = 1;
	return 1;
#else
	(void)b; (void)zstd_mask; (void)raw_base_srcs; (void)ecc_masks;
	return 0;
#endif
}

int accel_zstd_sha_batch_collect(accel_backend_t *b,
                                 uint8_t *const dsts[],
                                 const size_t dst_caps[],
                                 size_t out_lens[],
                                 uint16_t crcs_out[4]) {
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->inflight_active || !b->inflight_is_fused) return -1;
	b->inflight_active   = 0;
	b->inflight_is_fused = 0;

	uint64_t t0 = accel_now_ns();
	uint64_t resp = 0;
	if (fpga_wait_seq(b, b->inflight_seq, &resp) != 0) {
		b->last_hw_wait_ns = accel_now_ns() - t0;
		return -1;
	}
	const volatile uint64_t *w = (const volatile uint64_t *)(const void *)b->ddr_map;
	uint64_t resp1 = w[10]; // Word 10 = {crc3, crc2, crc1, crc0}
	uint64_t t1 = accel_now_ns();
	b->last_hw_wait_ns = t1 - t0;

	if (crcs_out) {
		for (int k = 0; k < b->inflight_sha_count; k++) {
			crcs_out[k] = (uint16_t)((resp1 >> (k * 16)) & 0xFFFFU);
		}
	}

	for (int k = 0; k < b->inflight_sha_count; k++) {
		if (!((b->inflight_zmask >> k) & 1U)) {
			if (out_lens) out_lens[k] = 0;
			continue;
		}
		size_t olen = (size_t)((resp >> (k * 16)) & 0xFFFFU);
		if (olen == 0 || olen > OFF_SLOT_STEP || !dsts || !dst_caps || !out_lens || olen > dst_caps[k]) {
			b->last_ddr_rd_ns = accel_now_ns() - t1;
			return -1;
		}
		ddr_copy_from(dsts[k],
		              b->ddr_map + OFF_OUT_BASE + (size_t)k * OFF_SLOT_STEP,
		              olen);
		out_lens[k] = olen;
	}
	b->last_ddr_rd_ns = accel_now_ns() - t1;
	return 0;
#else
	(void)b; (void)dsts; (void)dst_caps; (void)out_lens; (void)crcs_out;
	return -1;
#endif
}

int accel_zstd_batch(accel_backend_t *b,
                     int count,
                     const uint8_t *const srcs[],
                     const size_t src_lens[],
                     uint8_t *const dsts[],
                     const size_t dst_caps[],
                     size_t out_lens[],
                     int *used_fpga_out) {
	if (!b || count <= 0 || count > ACCEL_MAX_LANES) return -1;

	int sub = accel_zstd_batch_submit(b, count, srcs, src_lens);
	if (sub == 1) {
		uint64_t sub_wr   = b->last_ddr_wr_ns;
		uint64_t sub_wait = b->last_hw_wait_ns;
		if (accel_zstd_batch_collect(b, dsts, dst_caps, out_lens) == 0) {
			b->last_ddr_wr_ns  += sub_wr;
			b->last_hw_wait_ns += sub_wait;
			if (used_fpga_out) *used_fpga_out = 1;
			return 0;
		}
	}

	// Software fallback (dual-core parallel on ARM Cortex-A9 / host!)
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
	if (used_fpga_out) *used_fpga_out = 0;

	sw_zstd_worker_t *w = (count >= 2) ? sw_zstd_worker_get(b) : NULL;
	if (w) {
		int mid = count / 2;
		pthread_mutex_lock(&w->mu);
		w->level      = b->zstd_level;
		w->start_idx  = mid;
		w->end_idx    = count;
		w->srcs       = srcs;
		w->src_lens   = src_lens;
		w->dsts       = dsts;
		w->dst_caps   = dst_caps;
		w->out_lens   = out_lens;
		w->err        = 0;
		w->work_ready = 1;
		pthread_cond_signal(&w->cv_work);
		pthread_mutex_unlock(&w->mu);

		int err0 = 0;
		for (int k = 0; k < mid; k++) {
			size_t ret = ZSTD_compressCCtx((ZSTD_CCtx *)b->zstd_cctx,
			                               dsts[k], dst_caps[k],
			                               srcs[k], src_lens[k], b->zstd_level);
			if (ZSTD_isError(ret)) {
				err0 = -1;
				break;
			}
			out_lens[k] = ret;
		}

		pthread_mutex_lock(&w->mu);
		while (w->work_ready) {
			pthread_cond_wait(&w->cv_done, &w->mu);
		}
		int err1 = w->err;
		pthread_mutex_unlock(&w->mu);
		return (err0 == 0 && err1 == 0) ? 0 : -1;
	}

	for (int k = 0; k < count; k++) {
		size_t ret = ZSTD_compressCCtx((ZSTD_CCtx *)b->zstd_cctx,
		                               dsts[k], dst_caps[k],
		                               srcs[k], src_lens[k], b->zstd_level);
		if (ZSTD_isError(ret)) return -1;
		out_lens[k] = ret;
	}
	return 0;
}

size_t accel_zstd_compress(accel_backend_t *b,
                           const uint8_t *src, size_t src_len,
                           uint8_t *dst, size_t dst_cap,
                           int *used_fpga_out) {
	const uint8_t *srcs[1] = { src };
	size_t lens[1] = { src_len };
	uint8_t *dsts[1] = { dst };
	size_t caps[1] = { dst_cap };
	size_t olens[1] = { 0 };
	if (accel_zstd_batch(b, 1, srcs, lens, dsts, caps, olens, used_fpga_out) != 0) {
		return 0;
	}
	return olens[0];
}

int accel_flac_batch(accel_backend_t *b,
                     int count,
                     int num_frames_per_hunk,
                     const uint8_t *const srcs[],
                     uint8_t *const dsts[],
                     const size_t dst_caps[],
                     size_t out_lens[],
                     int *used_fpga_out) {
	if (used_fpga_out) *used_fpga_out = 0;
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
	if (!b || count <= 0 || count > ACCEL_MAX_LANES) return -1;
	if (num_frames_per_hunk != 1 && num_frames_per_hunk != 2) return -1;
#if defined(__arm__) || defined(__aarch64__)
	if (!b->fpga_has_flac || !b->ddr_map || b->inflight_active) return -1;

	uint64_t t0 = accel_now_ns();
	size_t in_bytes = (size_t)num_frames_per_hunk * 9408U;
	uint64_t mask = 0;
	for (int k = 0; k < count; k++) {
		ddr_copy_to(b->ddr_map + OFF_IN_BASE + (size_t)k * OFF_SLOT_STEP,
		            srcs[k], in_bytes);
		mask |= (1ULL << k);
	}
	uint64_t t1 = accel_now_ns();
	b->last_ddr_wr_ns = t1 - t0;

	uint64_t resp = 0;
	if (fpga_exec_cmd(b, CMD_FLAC_ENCODE, (uint64_t)num_frames_per_hunk, mask, &resp) != 0) {
		b->last_hw_wait_ns = accel_now_ns() - t1;
		return -1;
	}
	uint64_t t2 = accel_now_ns();
	b->last_hw_wait_ns = t2 - t1;

	for (int k = 0; k < count; k++) {
		size_t olen = (size_t)((resp >> (k * 16)) & 0xFFFFU);
		if (olen == 0 || olen > OFF_SLOT_STEP || olen > dst_caps[k]) {
			b->last_ddr_rd_ns = accel_now_ns() - t2;
			return -1;
		}
		ddr_copy_from(dsts[k],
		              b->ddr_map + OFF_OUT_BASE + (size_t)k * OFF_SLOT_STEP,
		              olen);
		out_lens[k] = olen;
	}
	b->last_ddr_rd_ns = accel_now_ns() - t2;
	if (used_fpga_out) *used_fpga_out = 1;
	return 0;
#else
	(void)srcs; (void)dsts; (void)dst_caps; (void)out_lens;
	return -1;
#endif
}

int accel_sha1_init(accel_backend_t *b, int *used_fpga_out) {
	if (used_fpga_out) *used_fpga_out = 0;
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
#if defined(__arm__) || defined(__aarch64__)
	if (b && b->fpga_has_sha1 && b->ddr_map && !b->inflight_active) {
		uint64_t t0 = accel_now_ns();
		int rc = fpga_exec_cmd(b, CMD_SHA1_INIT, 0, 0, NULL);
		b->last_hw_wait_ns = accel_now_ns() - t0;
		if (rc == 0) {
			if (used_fpga_out) *used_fpga_out = 1;
			return 0;
		}
	}
#else
	(void)b;
#endif
	return -1;
}

int accel_sha1_update_crc(accel_backend_t *b,
                          const uint8_t *data, size_t len,
                          int do_finish,
                          int do_crc16, uint16_t crc_hunkbytes,
                          uint16_t crcs_out[4],
                          uint8_t digest_out[20],
                          int *used_fpga_out) {
	if (used_fpga_out) *used_fpga_out = 0;
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
#if defined(__arm__) || defined(__aarch64__)
	if (b && b->fpga_has_sha1 && b->ddr_map && !b->inflight_active && len <= ACCEL_MAX_SHA_CHUNK) {
		uint64_t t0 = accel_now_ns();
		if (len > 0) {
			ddr_copy_to(b->ddr_map + OFF_SHA_BASE, data, len);
		}
		uint64_t t1 = accel_now_ns();
		b->last_ddr_wr_ns = t1 - t0;

		uint64_t arg0 = (uint64_t)len;
		if (do_finish) arg0 |= (1ULL << 32);
		if (do_crc16)  arg0 |= (1ULL << 33);
		uint64_t arg1 = (uint64_t)crc_hunkbytes;

		uint64_t resp = 0;
		int rc = fpga_exec_cmd(b, CMD_SHA1_UPDATE, arg0, arg1, &resp);
		if (rc == 0) {
			if (do_crc16 && crcs_out) {
				crcs_out[0] = (uint16_t)((resp >>  0) & 0xFFFFU);
				crcs_out[1] = (uint16_t)((resp >> 16) & 0xFFFFU);
				crcs_out[2] = (uint16_t)((resp >> 32) & 0xFFFFU);
				crcs_out[3] = (uint16_t)((resp >> 48) & 0xFFFFU);
			}
			if (do_finish && digest_out) {
				fpga_read_digest(b, digest_out);
			}
			b->last_hw_wait_ns = accel_now_ns() - t1;
			if (used_fpga_out) *used_fpga_out = 1;
			return 0;
		}
		b->last_hw_wait_ns = accel_now_ns() - t1;
	}
#else
	(void)b; (void)data; (void)len; (void)do_finish;
	(void)do_crc16; (void)crc_hunkbytes; (void)crcs_out; (void)digest_out;
#endif
	return -1;
}

int accel_sha1_update_submit_crc(accel_backend_t *b, const uint8_t *data, size_t len,
                                 int do_finish, int do_crc16, uint16_t crc_hunkbytes) {
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_has_sha1 || !b->ddr_map || b->inflight_active || len > ACCEL_MAX_SHA_CHUNK) return 0;
	uint64_t t0 = accel_now_ns();
	if (len > 0) {
		ddr_copy_to(b->ddr_map + OFF_SHA_BASE, data, len);
	}
	uint64_t t1 = accel_now_ns();
	uint64_t arg0 = (uint64_t)len;
	if (do_finish) arg0 |= (1ULL << 32);
	if (do_crc16)  arg0 |= (1ULL << 33);
	uint64_t arg1 = do_crc16 ? (uint64_t)crc_hunkbytes : 0ULL;
	b->inflight_seq    = fpga_ring_doorbell(b, CMD_SHA1_UPDATE, arg0, arg1);
	b->last_ddr_wr_ns  = t1 - t0;
	b->last_hw_wait_ns = accel_now_ns() - t1;
	b->inflight_active = 1;
	return 1;
#else
	(void)b; (void)data; (void)len; (void)do_finish; (void)do_crc16; (void)crc_hunkbytes;
	return 0;
#endif
}

int accel_sha1_update_collect_crc(accel_backend_t *b, int do_finish,
                                  int do_crc16, uint16_t crcs_out[4], uint8_t digest_out[20]) {
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->inflight_active) return -1;
	b->inflight_active = 0;
	uint64_t t0 = accel_now_ns();
	uint64_t resp = 0;
	if (fpga_wait_seq(b, b->inflight_seq, &resp) != 0) {
		b->last_hw_wait_ns = accel_now_ns() - t0;
		return -1;
	}
	if (do_crc16 && crcs_out) {
		crcs_out[0] = (uint16_t)((resp >>  0) & 0xFFFFU);
		crcs_out[1] = (uint16_t)((resp >> 16) & 0xFFFFU);
		crcs_out[2] = (uint16_t)((resp >> 32) & 0xFFFFU);
		crcs_out[3] = (uint16_t)((resp >> 48) & 0xFFFFU);
	}
	if (do_finish && digest_out) {
		fpga_read_digest(b, digest_out);
	}
	b->last_hw_wait_ns = accel_now_ns() - t0;
	return 0;
#else
	(void)b; (void)do_finish; (void)do_crc16; (void)crcs_out; (void)digest_out;
	return -1;
#endif
}

int accel_sha1_update_submit(accel_backend_t *b, const uint8_t *data, size_t len, int do_finish) {
	return accel_sha1_update_submit_crc(b, data, len, do_finish, 0, 0);
}

int accel_sha1_update_collect(accel_backend_t *b, int do_finish, uint8_t digest_out[20]) {
	return accel_sha1_update_collect_crc(b, do_finish, 0, NULL, digest_out);
}

int accel_sha1_final(accel_backend_t *b, uint8_t digest_out[20], int *used_fpga_out) {
	if (used_fpga_out) *used_fpga_out = 0;
	if (b) {
		b->last_ddr_wr_ns  = 0;
		b->last_ddr_rd_ns  = 0;
		b->last_hw_wait_ns = 0;
	}
#if defined(__arm__) || defined(__aarch64__)
	if (b && b->fpga_has_sha1 && b->ddr_map && !b->inflight_active) {
		uint64_t t0 = accel_now_ns();
		int rc = fpga_exec_cmd(b, CMD_SHA1_FINAL, 0, 0, NULL);
		if (rc == 0) {
			fpga_read_digest(b, digest_out);
			b->last_hw_wait_ns = accel_now_ns() - t0;
			if (used_fpga_out) *used_fpga_out = 1;
			return 0;
		}
		b->last_hw_wait_ns = accel_now_ns() - t0;
	}
#else
	(void)b; (void)digest_out;
#endif
	return -1;
}

int accel_video_write(accel_backend_t *b, const uint16_t *cells_80x30) {
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_has_video || !b->ddr_map || !cells_80x30) return -1;
	if (b->inflight_active) return 0; // Never collide with an in-flight Zstd/SHA-1 command!
	ddr_copy_to(b->ddr_map + OFF_VID_BASE, (const uint8_t *)cells_80x30, 4800U);
	return fpga_exec_cmd(b, CMD_VIDEO_WRITE, 600ULL, 0, NULL);
#else
	(void)b; (void)cells_80x30;
	return 0;
#endif
}

int accel_video_reset_splash(accel_backend_t *b) {
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_has_video || !b->ddr_map) return -1;
	if (b->inflight_active) return 0;
	return fpga_exec_cmd(b, CMD_VIDEO_WRITE, 0ULL, 0, NULL);
#else
	(void)b;
	return 0;
#endif
}

int accel_read_osd_pad(accel_backend_t *b,
                       uint32_t *osd_out, uint8_t *trigs_out,
                       uint16_t *joy_live_out, uint16_t *joy_edge_out) {
	if (osd_out)      *osd_out      = 0;
	if (trigs_out)    *trigs_out    = 0;
	if (joy_live_out) *joy_live_out = 0;
	if (joy_edge_out) *joy_edge_out = 0;
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_has_video || !b->ddr_map) return -1;
	if (b->inflight_active) return -1;
	uint64_t resp = 0;
	if (fpga_exec_cmd(b, CMD_READ_OSD, 0, 0, &resp) != 0) return -1;
	if (osd_out) {
		uint32_t lo = (uint32_t)(resp & 0xFFFFU);
		uint32_t hi = (uint32_t)((resp >> 44) & 0xFFFFU);
		*osd_out = lo | (hi << 16);
	}
	if (trigs_out) {
		uint8_t t = (uint8_t)((resp >> 16) & 0x03U);
		if ((resp >> 42) & 1ULL) t |= ACCEL_OSD_TRIG_CANCEL;
		if ((resp >> 43) & 1ULL) t |= ACCEL_OSD_TRIG_EXTRACT;
		*trigs_out = t;
	}
	if (joy_live_out) *joy_live_out = (uint16_t)((resp >> 18) & 0x0FFFU);
	if (joy_edge_out) *joy_edge_out = (uint16_t)((resp >> 30) & 0x0FFFU);
	return 0;
#else
	(void)b;
	return -1;
#endif
}

int accel_read_osd(accel_backend_t *b, uint32_t *osd_out, uint8_t *trigs_out) {
	return accel_read_osd_pad(b, osd_out, trigs_out, NULL, NULL);
}

int accel_write_osd(accel_backend_t *b, uint32_t osd_val) {
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_has_video || !b->ddr_map) return -1;
	if (b->fpga_ver_maj < 1 || (b->fpga_ver_maj == 1 && b->fpga_ver_min < 4)) return -1;
	if (b->inflight_active) return -1;
	uint32_t mask = (b->fpga_ver_maj > 1 || (b->fpga_ver_maj == 1 && b->fpga_ver_min >= 9))
	                    ? 0x3FDFAEFEU : 0x00DFAEFEU;
	uint64_t arg0 = (uint64_t)(osd_val & mask);
	return fpga_exec_cmd(b, CMD_WRITE_OSD, arg0, 0, NULL);
#else
	(void)b; (void)osd_val;
	return -1;
#endif
}

int accel_fpga_alive(accel_backend_t *b) {
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->fpga_detected || !b->ddr_map) return 0;
	const volatile uint64_t *w = (const volatile uint64_t *)(const void *)b->ddr_map;
	__sync_synchronize();
	uint64_t ident = w[0];
	if ((uint32_t)(ident & 0xFFFFFFFFU) != MAGIC_CHDZ) return 0;
	uint64_t hb = w[1];
	if (hb != b->last_hb) {
		b->last_hb = hb;
		return 1;
	}
	usleep(1500);
	__sync_synchronize();
	hb = w[1];
	if (hb != b->last_hb) {
		b->last_hb = hb;
		return 1;
	}
	return 0;
#else
	return (b && b->fpga_detected) ? 1 : 0;
#endif
}

void accel_bench_ddr_copy(accel_backend_t *b, double *wr_mibs_out, double *rd_mibs_out) {
	if (wr_mibs_out) *wr_mibs_out = 0.0;
	if (rd_mibs_out) *rd_mibs_out = 0.0;
#if defined(__arm__) || defined(__aarch64__)
	if (!b || !b->ddr_map) return;
	const size_t SZ = 64 * 1024;
	const int ITERS = 64; // 4 MiB total
	void *mem = NULL;
	if (posix_memalign(&mem, 32, SZ) != 0 || !mem) return;
	uint8_t *buf = (uint8_t *)mem;
	memset(buf, 0x3C, SZ);

	uint64_t t0 = monotonic_us();
	for (int i = 0; i < ITERS; i++) {
		ddr_copy_to(b->ddr_map + OFF_SHA_BASE, buf, SZ);
	}
	__sync_synchronize();
	uint64_t t1 = monotonic_us();
	for (int i = 0; i < ITERS; i++) {
		ddr_copy_from(buf, b->ddr_map + OFF_SHA_BASE, SZ);
	}
	uint64_t t2 = monotonic_us();
	free(buf);

	double mb = (double)(SZ * ITERS) / (1024.0 * 1024.0);
	if (wr_mibs_out && t1 > t0) *wr_mibs_out = mb / ((double)(t1 - t0) / 1e6);
	if (rd_mibs_out && t2 > t1) *rd_mibs_out = mb / ((double)(t2 - t1) / 1e6);
#else
	(void)b;
#endif
}
