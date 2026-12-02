#ifndef CHD_ACCEL_BACKEND_H
#define CHD_ACCEL_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#define ACCEL_MAX_LANES      4
#define ACCEL_MAX_ZSTD_IN    20480U
#define ACCEL_MAX_SHA_CHUNK  81920U

typedef struct {
	int      fpga_detected;
	int      fpga_has_zstd;
	int      fpga_has_sha1;
	int      fpga_has_flac;
	int      fpga_has_fused;
	int      fpga_has_high_comp;
	int      fpga_has_sdram_chains;
	int      fpga_has_video;
	int      force_sw;
	int      hybrid_mode;      // 1 = Hybrid: FPGA SHA-1/CRC16/FLAC + Dual-Core ARM libzstd (L1..L19)
	int      high_comp;        // 1 = High/Ultra, 0 = Fast
	uint8_t  fpga_ver_maj;
	uint8_t  fpga_ver_min;
	uint8_t  fpga_lanes;
	uint8_t  fpga_flags;
	int      zstd_level;       // 1..19
	void    *zstd_cctx;
	void    *sw_zstd_worker; // Lazy 2nd-core SW Zstd worker for dual-core --sw mode

	// Mapped 320 KiB DDR3 shared window at 0x3000_0000 (ARM only)
	int               lock_fd;
	int               mem_fd;
	volatile uint8_t *ddr_map;
	uint32_t          cmd_seq;
	uint64_t          last_hb;

	// Non-blocking in-flight command state (1 command in flight at a time)
	int               inflight_active;
	int               inflight_is_fused;
	uint32_t          inflight_seq;
	int               inflight_z_count;
	int               inflight_sha_count;
	uint8_t           inflight_zmask;

	// Last-call micro-telemetry (nanoseconds, updated by each FPGA command)
	uint64_t          last_ddr_wr_ns;
	uint64_t          last_ddr_rd_ns;
	uint64_t          last_hw_wait_ns;
} accel_backend_t;

int  accel_init(accel_backend_t *b, int zstd_level);
int  accel_init_ex(accel_backend_t *b, int zstd_level, int force_sw);
void accel_set_force_sw(accel_backend_t *b, int force_sw);
void accel_set_modes(accel_backend_t *b, int force_sw, int hybrid_mode);
int  accel_reload_bitstream(accel_backend_t *b, int want_sdram,
                            char *msg_out, size_t msg_sz);
void accel_free(accel_backend_t *b);

// Synchronous batch Zstd (1..4 lanes on FPGA, or SW fallback)
int accel_zstd_batch(accel_backend_t *b,
                     int count,
                     const uint8_t *const srcs[],
                     const size_t src_lens[],
                     uint8_t *const dsts[],
                     const size_t dst_caps[],
                     size_t out_lens[],
                     int *used_fpga_out);

// Non-blocking FPGA Zstd batch (allows ARM to prep Batch N+1 while FPGA compresses Batch N!)
// Returns 1 if submitted asynchronously to FPGA, 0 if FPGA unavailable (caller should use sync SW), -1 on error.
int accel_zstd_batch_submit(accel_backend_t *b,
                            int count,
                            const uint8_t *const srcs[],
                            const size_t src_lens[]);
int accel_zstd_batch_collect(accel_backend_t *b,
                             uint8_t *const dsts[],
                             const size_t dst_caps[],
                             size_t out_lens[]);

// Non-blocking Fused v1.6 Zstd + SHA-1 + CRC-16 + on-the-fly ECC-zero batch
// Copies each raw 2352B*fph hunk to DDR3 ONCE; FPGA hashes raw+96B zero subcode,
// computes per-hunk CRC-16 (returned in crcs_out), zeros ECC/sync per ecc_masks,
// and compresses lanes enabled in zstd_mask in parallel!
int accel_zstd_sha_batch_submit(accel_backend_t *b,
                                int sha_count,
                                uint32_t fph,
                                uint8_t zstd_mask,
                                const uint8_t *const raw_base_srcs[],
                                const uint8_t ecc_masks[4]);
int accel_zstd_sha_batch_collect(accel_backend_t *b,
                                 uint8_t *const dsts[],
                                 const size_t dst_caps[],
                                 size_t out_lens[],
                                 uint16_t crcs_out[4]);

// Single-block convenience wrapper
size_t accel_zstd_compress(accel_backend_t *b,
                           const uint8_t *src, size_t src_len,
                           uint8_t *dst, size_t dst_cap,
                           int *used_fpga_out);

// Synchronous batch Hardware FLAC (1..4 audio hunks, num_frames_per_hunk = 1 or 2 x 2352 stereo samples)
// Input slots are big-endian CD audio bytes (9,408 B for 1 frame, 18,816 B for 2 frames).
// Returns 0 on FPGA success (*used_fpga_out = 1), or -1 if unavailable (caller uses ARM libFLAC fallback).
int accel_flac_batch(accel_backend_t *b,
                     int count,
                     int num_frames_per_hunk,
                     const uint8_t *const srcs[],
                     uint8_t *const dsts[],
                     const size_t dst_caps[],
                     size_t out_lens[],
                     int *used_fpga_out);

// Synchronous streaming SHA-1 + simultaneous per-hunk CCITT CRC-16 (up to 81,920 B/call)
int accel_sha1_init(accel_backend_t *b, int *used_fpga_out);
int accel_sha1_update_crc(accel_backend_t *b,
                          const uint8_t *data, size_t len,
                          int do_finish,
                          int do_crc16, uint16_t crc_hunkbytes,
                          uint16_t crcs_out[4],
                          uint8_t digest_out[20],
                          int *used_fpga_out);
int accel_sha1_final(accel_backend_t *b, uint8_t digest_out[20], int *used_fpga_out);

// Non-blocking SHA-1 (+ optional 4x per-hunk CRC-16) update for overlapping verify/extract!
int accel_sha1_update_submit_crc(accel_backend_t *b, const uint8_t *data, size_t len,
                                 int do_finish, int do_crc16, uint16_t crc_hunkbytes);
int accel_sha1_update_collect_crc(accel_backend_t *b, int do_finish,
                                  int do_crc16, uint16_t crcs_out[4], uint8_t digest_out[20]);
int accel_sha1_update_submit(accel_backend_t *b, const uint8_t *data, size_t len, int do_finish);
int accel_sha1_update_collect(accel_backend_t *b, int do_finish, uint8_t digest_out[20]);

// 80x30 Hardware HDMI/CRT Text Framebuffer, Core OSD status & hps_io Pad Input
// `cells` must point to 2400 uint16_t cells (80x30, 4800 bytes).
#define ACCEL_OSD_TRIG_RIP     0x01U
#define ACCEL_OSD_TRIG_CONV    0x02U
#define ACCEL_OSD_TRIG_CANCEL  0x04U
#define ACCEL_OSD_TRIG_EXTRACT 0x08U

#define ACCEL_PAD_RIGHT      (1U << 0)
#define ACCEL_PAD_LEFT       (1U << 1)
#define ACCEL_PAD_DOWN       (1U << 2)
#define ACCEL_PAD_UP         (1U << 3)
#define ACCEL_PAD_A          (1U << 4)
#define ACCEL_PAD_B          (1U << 5)
#define ACCEL_PAD_SELECT     (1U << 6)
#define ACCEL_PAD_START      (1U << 7)

int accel_video_write(accel_backend_t *b, const uint16_t *cells_80x30);
int accel_video_reset_splash(accel_backend_t *b);
int accel_read_osd(accel_backend_t *b, uint32_t *osd_out, uint8_t *trigs_out);
int accel_read_osd_pad(accel_backend_t *b,
                       uint32_t *osd_out, uint8_t *trigs_out,
                       uint16_t *joy_live_out, uint16_t *joy_edge_out);
int accel_write_osd(accel_backend_t *b, uint32_t osd_val);
int accel_fpga_alive(accel_backend_t *b);

// Diagnostic benchmark helper (used by chd_probe to measure pure DDR3 burst copy MB/s)
void accel_bench_ddr_copy(accel_backend_t *b, double *wr_mibs_out, double *rd_mibs_out);

#endif
