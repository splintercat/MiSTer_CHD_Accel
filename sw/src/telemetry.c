#define _GNU_SOURCE
#include "telemetry.h"

#include <string.h>
#include <time.h>

uint64_t telemetry_now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void telemetry_reset(chd_telemetry_t *t) {
	memset(t, 0, sizeof(*t));
	t->start_ns = telemetry_now_ns();
}

void telemetry_add(chd_telemetry_t *dst, const chd_telemetry_t *src) {
	dst->disk_read_ns     += src->disk_read_ns;
	dst->disk_read_bg_ns  += src->disk_read_bg_ns;
	dst->prep_ecc_ns      += src->prep_ecc_ns;
	dst->sha1_arm_ns   += src->sha1_arm_ns;
	dst->zstd_arm_ns   += src->zstd_arm_ns;
	dst->flac_arm_ns   += src->flac_arm_ns;
	dst->fpga_wait_ns     += src->fpga_wait_ns;
	dst->fpga_ddr_wr_ns   += src->fpga_ddr_wr_ns;
	dst->fpga_ddr_rd_ns   += src->fpga_ddr_rd_ns;
	dst->fpga_zstd_ns     += src->fpga_zstd_ns;
	dst->fpga_sha1_ns     += src->fpga_sha1_ns;
	dst->fpga_flac_ns     += src->fpga_flac_ns;
	dst->disk_write_ns    += src->disk_write_ns;
	dst->disk_write_bg_ns += src->disk_write_bg_ns;
	dst->disk_sync_ns     += src->disk_sync_ns;
	dst->verify_ns        += src->verify_ns;
	dst->is_extract       |= src->is_extract;
	dst->raw_bytes_in  += src->raw_bytes_in;
	dst->chd_bytes_out += src->chd_bytes_out;
	dst->total_hunks   += src->total_hunks;
	dst->hunks_done    += src->hunks_done;
	dst->hunks_cdzs    += src->hunks_cdzs;
	dst->hunks_cdfl    += src->hunks_cdfl;
	dst->hunks_self    += src->hunks_self;
	dst->hunks_none    += src->hunks_none;
}

static uint64_t tracked_total_ns(const chd_telemetry_t *t) {
	return t->disk_read_ns + t->prep_ecc_ns + t->sha1_arm_ns +
	       t->zstd_arm_ns + t->flac_arm_ns + t->fpga_wait_ns +
	       t->disk_write_ns;
}

const char *telemetry_bottleneck_label(const chd_telemetry_t *t, double *dominant_pct_out) {
	uint64_t total = tracked_total_ns(t);
	if (total == 0) {
		if (dominant_pct_out) *dominant_pct_out = (t->verify_ns > 0) ? 100.0 : 0.0;
		return (t->verify_ns > 0) ? "VERIFYING" : "STARTING";
	}

	uint64_t arm_cpu_ns  = t->prep_ecc_ns + t->sha1_arm_ns + t->zstd_arm_ns + t->flac_arm_ns;
	uint64_t disk_io_ns  = t->disk_read_ns + t->disk_write_ns;
	uint64_t fpga_ddr_ns = t->fpga_ddr_wr_ns + t->fpga_ddr_rd_ns;
	uint64_t fpga_sub_ns = fpga_ddr_ns + t->fpga_zstd_ns + t->fpga_sha1_ns + t->fpga_flac_ns;
	uint64_t fpga_oth_ns = (t->fpga_wait_ns > fpga_sub_ns) ? (t->fpga_wait_ns - fpga_sub_ns) : 0ULL;

	struct {
		const char *name;
		uint64_t    ns;
	} buckets[] = {
		{ "DISK READ",  t->disk_read_ns },
		{ "DISK WRITE", t->disk_write_ns },
		{ "ARM ZSTD",   t->zstd_arm_ns },
		{ "ARM FLAC",   t->flac_arm_ns },
		{ "ARM SHA-1",  t->sha1_arm_ns },
		{ "ARM ECC",    t->prep_ecc_ns },
		{ "FPGA DDR",   fpga_ddr_ns },
		{ "FPGA ZSTD",  t->fpga_zstd_ns },
		{ "FPGA SHA-1", t->fpga_sha1_ns },
		{ "FPGA FLAC",  t->fpga_flac_ns },
		{ "FPGA WAIT",  fpga_oth_ns },
	};

	size_t best = 0;
	for (size_t i = 1; i < sizeof(buckets) / sizeof(buckets[0]); i++) {
		if (buckets[i].ns > buckets[best].ns) best = i;
	}

	double best_pct = 100.0 * (double)buckets[best].ns / (double)total;
	if (best_pct < 38.0) {
		// No single sub-stage > 38%: report grouped subsystem winner
		if (arm_cpu_ns >= disk_io_ns && arm_cpu_ns >= t->fpga_wait_ns) {
			if (dominant_pct_out) *dominant_pct_out = 100.0 * (double)arm_cpu_ns / (double)total;
			return "ARM CPU";
		} else if (disk_io_ns >= t->fpga_wait_ns) {
			if (dominant_pct_out) *dominant_pct_out = 100.0 * (double)disk_io_ns / (double)total;
			return "DISK I/O";
		} else {
			if (dominant_pct_out) *dominant_pct_out = 100.0 * (double)t->fpga_wait_ns / (double)total;
			return "FPGA WAIT";
		}
	}

	if (dominant_pct_out) *dominant_pct_out = best_pct;
	return buckets[best].name;
}

void telemetry_format_line(const chd_telemetry_t *t, char *buf, size_t buflen) {
	uint64_t total = tracked_total_ns(t);
	if (total == 0) {
		if (t->verify_ns > 0) {
			snprintf(buf, buflen, "Verifying existing CHD (%.1fs)", (double)t->verify_ns / 1e9);
		} else {
			snprintf(buf, buflen, "Bottleneck: STARTING...");
		}
		return;
	}

	double dom_pct = 0.0;
	const char *dom = telemetry_bottleneck_label(t, &dom_pct);
	double rd_p   = 100.0 * (double)t->disk_read_ns  / (double)total;
	double wr_p   = 100.0 * (double)t->disk_write_ns / (double)total;
	double arm_p  = 100.0 * (double)(t->prep_ecc_ns + t->sha1_arm_ns + t->zstd_arm_ns + t->flac_arm_ns) / (double)total;

	if (t->fpga_wait_ns > 0) {
		double ddr_p = 100.0 * (double)(t->fpga_ddr_wr_ns + t->fpga_ddr_rd_ns) / (double)total;
		double fz_p  = 100.0 * (double)t->fpga_zstd_ns / (double)total;
		double fs_p  = 100.0 * (double)t->fpga_sha1_ns / (double)total;
		double ff_p  = 100.0 * (double)t->fpga_flac_ns / (double)total;
		snprintf(buf, buflen,
		         "Bottleneck: %-10s (%4.1f%%) | Rd:%4.1f%% Wr:%4.1f%% ARM:%4.1f%% DDR:%4.1f%% FZ:%4.1f%% FS:%4.1f%% FF:%4.1f%%",
		         dom, dom_pct, rd_p, wr_p, arm_p, ddr_p, fz_p, fs_p, ff_p);
	} else {
		double fpga_p = 100.0 * (double)t->fpga_wait_ns / (double)total;
		snprintf(buf, buflen,
		         "Bottleneck: %-10s (%4.1f%%) | Rd:%4.1f%% Wr:%4.1f%% ARM:%4.1f%% FPGA:%4.1f%%",
		         dom, dom_pct, rd_p, wr_p, arm_p, fpga_p);
	}
}

void telemetry_print_report(FILE *out, const char *title, const chd_telemetry_t *t) {
	uint64_t now_ns  = (t->end_ns > t->start_ns) ? t->end_ns : telemetry_now_ns();
	double   wall_s  = (double)(now_ns - t->start_ns) / 1e9;
	if (wall_s <= 0.0) wall_s = 1e-6;

	uint64_t conv_ns = tracked_total_ns(t);
	if (conv_ns == 0) conv_ns = 1;

	double in_mb     = (double)t->raw_bytes_in  / (1024.0 * 1024.0);
	double out_mb    = (double)t->chd_bytes_out / (1024.0 * 1024.0);
	double ratio     = (t->raw_bytes_in > 0) ? (100.0 * (double)t->chd_bytes_out / (double)t->raw_bytes_in) : 0.0;
	double conv_s    = (double)conv_ns / 1e9;
	double speed_mbs = (conv_s > 0.0) ? ((t->is_extract ? out_mb : in_mb) / conv_s) : 0.0;

	double dom_pct = 0.0;
	const char *dom = telemetry_bottleneck_label(t, &dom_pct);

	fprintf(out, "--------------------------------------------------------------------\n");
	fprintf(out, "  Telemetry: %.55s\n", title);
	fprintf(out, "--------------------------------------------------------------------\n");
	if (t->is_extract) {
		fprintf(out, "  Size         : %.2f MiB (.chd) -> %.2f MiB (extracted, %.1f%%)\n", in_mb, out_mb, ratio);
	} else {
		fprintf(out, "  Size         : %.2f MiB -> %.2f MiB (%.1f%% of raw)\n", in_mb, out_mb, ratio);
	}
	fprintf(out, "  Hunks        : %u total (cdzs=%u, cdfl=%u, self=%u, raw=%u)\n",
	        t->total_hunks, t->hunks_cdzs, t->hunks_cdfl, t->hunks_self, t->hunks_none);
	if (t->is_extract) {
		fprintf(out, "  Throughput   : %.2f MiB/s out (extract %.1fs, wall %.1fs)\n",
		        speed_mbs, conv_s, wall_s);
		fprintf(out, "  Bottleneck   : %s (%.1f%% of extraction time)\n", dom, dom_pct);
	} else {
		fprintf(out, "  Throughput   : %.2f MiB/s (conv %.1fs, ver %.1fs, wall %.1fs)\n",
		        speed_mbs, conv_s, (double)t->verify_ns / 1e9, wall_s);
		fprintf(out, "  Bottleneck   : %s (%.1f%% of conversion time)\n", dom, dom_pct);
	}
	fprintf(out, "  Breakdown    :\n");
	if (t->disk_read_bg_ns > 0) {
		double rbg_s = (double)t->disk_read_bg_ns / 1e9;
		double rd_mbs = (rbg_s > 0.0) ? (in_mb / rbg_s) : 0.0;
		fprintf(out, "    Disk Read  : %6.2fs (%5.1f%%)  [bg %.1fs @ %.1f MiB/s]\n",
		        (double)t->disk_read_ns / 1e9, 100.0 * (double)t->disk_read_ns / (double)conv_ns,
		        rbg_s, rd_mbs);
	} else {
		fprintf(out, "    Disk Read  : %6.2fs (%5.1f%%)\n", (double)t->disk_read_ns / 1e9, 100.0 * (double)t->disk_read_ns / (double)conv_ns);
	}
	if (t->disk_write_bg_ns > 0) {
		double bg_s = (double)t->disk_write_bg_ns / 1e9;
		double wr_mbs = (bg_s > 0.0) ? (out_mb / bg_s) : 0.0;
		fprintf(out, "    Disk Write : %6.2fs (%5.1f%%)  [bg %.1fs @ %.1fM/s, sync %.1fs]\n",
		        (double)t->disk_write_ns / 1e9, 100.0 * (double)t->disk_write_ns / (double)conv_ns,
		        bg_s, wr_mbs, (double)t->disk_sync_ns / 1e9);
	} else {
		fprintf(out, "    Disk Write : %6.2fs (%5.1f%%)\n", (double)t->disk_write_ns / 1e9, 100.0 * (double)t->disk_write_ns / (double)conv_ns);
	}
	fprintf(out, "    %-10s : %6.2fs (%5.1f%%)\n",
	        t->is_extract ? "ARM Decode" : "ARM Zstd",
	        (double)t->zstd_arm_ns / 1e9, 100.0 * (double)t->zstd_arm_ns / (double)conv_ns);
	fprintf(out, "    ARM FLAC   : %6.2fs (%5.1f%%)\n", (double)t->flac_arm_ns   / 1e9, 100.0 * (double)t->flac_arm_ns   / (double)conv_ns);
	fprintf(out, "    ARM SHA-1  : %6.2fs (%5.1f%%)\n", (double)t->sha1_arm_ns   / 1e9, 100.0 * (double)t->sha1_arm_ns   / (double)conv_ns);
	fprintf(out, "    ARM ECC    : %6.2fs (%5.1f%%)\n", (double)t->prep_ecc_ns   / 1e9, 100.0 * (double)t->prep_ecc_ns   / (double)conv_ns);
	fprintf(out, "    FPGA Wait  : %6.2fs (%5.1f%%)\n", (double)t->fpga_wait_ns  / 1e9, 100.0 * (double)t->fpga_wait_ns  / (double)conv_ns);
	if (t->fpga_wait_ns > 0) {
		uint64_t ddr_ns = t->fpga_ddr_wr_ns + t->fpga_ddr_rd_ns;
		fprintf(out, "      DDR Copy : %6.2fs (%5.1f%%)  [wr %.2fs, rd %.2fs]\n",
		        (double)ddr_ns / 1e9, 100.0 * (double)ddr_ns / (double)conv_ns,
		        (double)t->fpga_ddr_wr_ns / 1e9, (double)t->fpga_ddr_rd_ns / 1e9);
		fprintf(out, "      HW Zstd  : %6.2fs (%5.1f%%)\n",
		        (double)t->fpga_zstd_ns / 1e9, 100.0 * (double)t->fpga_zstd_ns / (double)conv_ns);
		fprintf(out, "      HW SHA-1 : %6.2fs (%5.1f%%)\n",
		        (double)t->fpga_sha1_ns / 1e9, 100.0 * (double)t->fpga_sha1_ns / (double)conv_ns);
		fprintf(out, "      HW FLAC  : %6.2fs (%5.1f%%)\n",
		        (double)t->fpga_flac_ns / 1e9, 100.0 * (double)t->fpga_flac_ns / (double)conv_ns);
	}
	fprintf(out, "--------------------------------------------------------------------\n");
}
