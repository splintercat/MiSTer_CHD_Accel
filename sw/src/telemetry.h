#ifndef CHD_ACCEL_TELEMETRY_H
#define CHD_ACCEL_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
	uint64_t start_ns;
	uint64_t end_ns;

	// Cumulative stage wall-clock times (nanoseconds)
	uint64_t disk_read_ns;
	uint64_t disk_read_bg_ns;
	uint64_t prep_ecc_ns;
	uint64_t sha1_arm_ns;
	uint64_t zstd_arm_ns;
	uint64_t flac_arm_ns;
	uint64_t fpga_wait_ns;     // Total FPGA path time (= ddr_wr + ddr_rd + zstd + sha1 + flac)
	uint64_t fpga_ddr_wr_ns;   // ARM -> DDR3 O_SYNC burst copy time
	uint64_t fpga_ddr_rd_ns;   // DDR3 -> ARM O_SYNC burst copy time
	uint64_t fpga_zstd_ns;     // FPGA Zstd doorbell + polling wait time
	uint64_t fpga_sha1_ns;     // FPGA SHA-1 / CRC-16 doorbell + polling wait time
	uint64_t fpga_flac_ns;     // FPGA FLAC doorbell + polling wait time
	uint64_t disk_write_ns;
	uint64_t disk_write_bg_ns;
	uint64_t disk_sync_ns;
	uint64_t verify_ns;

	// Byte / hunk counters
	int      is_extract;       // 0 = compression (raw -> .chd), 1 = extraction (.chd -> .bin/.iso)
	uint64_t raw_bytes_in;     // Compression: raw disc bytes | Extraction: input .chd file bytes
	uint64_t chd_bytes_out;    // Compression: output .chd bytes | Extraction: extracted output bytes
	uint32_t total_hunks;
	uint32_t hunks_done;
	uint32_t hunks_cdzs;
	uint32_t hunks_cdfl;
	uint32_t hunks_self;
	uint32_t hunks_none;
} chd_telemetry_t;

uint64_t telemetry_now_ns(void);
void     telemetry_reset(chd_telemetry_t *t);
void     telemetry_add(chd_telemetry_t *dst, const chd_telemetry_t *src);

// Identify dominant bottleneck label (e.g. "ARM ZSTD", "DISK READ", "DISK WRITE", "FPGA WAIT")
const char *telemetry_bottleneck_label(const chd_telemetry_t *t, double *dominant_pct_out);

// Format a compact 1-line live bottleneck breakdown suitable for TUI/CLI status bars
void telemetry_format_line(const chd_telemetry_t *t, char *buf, size_t buflen);

// Print a full multi-line bottleneck & throughput report
void telemetry_print_report(FILE *out, const char *title, const chd_telemetry_t *t);

#endif
