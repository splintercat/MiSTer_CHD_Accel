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
	uint64_t fpga_wait_ns;
	uint64_t disk_write_ns;
	uint64_t disk_write_bg_ns;
	uint64_t disk_sync_ns;
	uint64_t verify_ns;

	// Byte / hunk counters
	uint64_t raw_bytes_in;
	uint64_t chd_bytes_out;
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
