#define _GNU_SOURCE
#include "fpga_fb.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline uint16_t make_cell(uint8_t ch, uint8_t fg, uint8_t bg) {
	return (uint16_t)(((uint16_t)(bg & 0x0FU) << 12) |
	                  ((uint16_t)(fg & 0x0FU) << 8)  |
	                  (uint16_t)(ch & 0x7FU));
}

void fpga_fb_clear(fpga_fb_t *fb) {
	uint16_t blank = make_cell(' ', FB_COL_GRAY, FB_COL_BG);
	for (int r = 0; r < FPGA_FB_ROWS; r++) {
		for (int c = 0; c < FPGA_FB_COLS; c++) {
			fb->cells[r][c] = blank;
		}
	}
	fb->cur_r = 0;
	fb->cur_c = 0;
	fb->fg    = FB_COL_GRAY;
	fb->bg    = FB_COL_BG;
	fb->rev   = 0;
	fb->bold  = 0;
}

void fpga_fb_puts(fpga_fb_t *fb, int row, int col, uint8_t fg, uint8_t bg, const char *s) {
	if (row < 0 || row >= FPGA_FB_ROWS || !s) return;
	int c = col;
	for (const unsigned char *p = (const unsigned char *)s; *p && c < FPGA_FB_COLS; p++) {
		if (c >= 0) {
			uint8_t ch = (*p >= 0x20 && *p <= 0x7E) ? *p : ' ';
			fb->cells[row][c] = make_cell(ch, fg, bg);
		}
		c++;
	}
}

static void fpga_fb_printf(fpga_fb_t *fb, int row, int col, uint8_t fg, uint8_t bg, const char *fmt, ...) {
	char buf[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	fpga_fb_puts(fb, row, col, fg, bg, buf);
}

void fpga_fb_hline(fpga_fb_t *fb, int row, int col, int len, uint8_t fg, uint8_t bg, uint8_t glyph) {
	if (row < 0 || row >= FPGA_FB_ROWS) return;
	for (int i = 0; i < len && col + i < FPGA_FB_COLS; i++) {
		if (col + i >= 0) {
			fb->cells[row][col + i] = make_cell(glyph, fg, bg);
		}
	}
}

void fpga_fb_bar(fpga_fb_t *fb, int row, int col, int width, double pct, uint8_t fg_fill, uint8_t fg_empty) {
	if (row < 0 || row >= FPGA_FB_ROWS || width <= 0) return;
	if (pct < 0.0) pct = 0.0;
	if (pct > 100.0) pct = 100.0;
	int filled = (int)((pct / 100.0) * (double)width + 0.5);
	for (int i = 0; i < width && col + i < FPGA_FB_COLS; i++) {
		if (col + i >= 0) {
			if (i < filled) {
				fb->cells[row][col + i] = make_cell(FB_GLYPH_FULL, fg_fill, FB_COL_BG);
			} else {
				fb->cells[row][col + i] = make_cell(FB_GLYPH_LIGHT, fg_empty, FB_COL_BG);
			}
		}
	}
}

static uint8_t ansi_to_pal(int code, int bold) {
	int base = code - 30;
	if (base < 0 || base > 7) return FB_COL_GRAY;
	static const uint8_t norm[8]   = { FB_COL_BG, FB_COL_RED, FB_COL_GREEN, FB_COL_YELLOW, FB_COL_BLUE, FB_COL_MAGENTA, FB_COL_CYAN, FB_COL_GRAY };
	static const uint8_t bright[8] = { FB_COL_DKGRAY, FB_COL_BRED, FB_COL_BGREEN, FB_COL_BYELLOW, FB_COL_BBLUE, FB_COL_BMAGENTA, FB_COL_BCYAN, FB_COL_WHITE };
	return bold ? bright[base] : norm[base];
}

void fpga_fb_write_ansi(fpga_fb_t *fb, const char *ansi_text) {
	fpga_fb_clear(fb);
	if (!ansi_text) return;

	// Center 68-col TUI cleanly inside 80x30 (left margin = 4, top margin = 2)
	const int left_pad = 4;
	fb->cur_r = 2;
	fb->cur_c = left_pad;

	int in_bar = 0;
	for (const unsigned char *p = (const unsigned char *)ansi_text; *p; ) {
		if (*p == 0x1B && p[1] == '[') {
			p += 2;
			int nums[4] = {0, 0, 0, 0};
			int ncnt = 0;
			while (*p && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) {
				if (*p >= '0' && *p <= '9') {
					int val = 0;
					while (*p >= '0' && *p <= '9') {
						if (val < 10000) val = val * 10 + (*p - '0');
						p++;
					}
					if (ncnt < 4) nums[ncnt++] = val;
				} else {
					p++;
				}
			}
			unsigned char cmd = *p ? *p++ : 0;
			if (cmd == 'J' && ncnt >= 1 && nums[0] == 2) {
				fpga_fb_clear(fb);
				fb->cur_r = 2;
				fb->cur_c = left_pad;
			} else if (cmd == 'H') {
				fb->cur_r = 2;
				fb->cur_c = left_pad;
			} else if (cmd == 'm') {
				if (ncnt == 0) {
					fb->fg = FB_COL_GRAY; fb->bg = FB_COL_BG; fb->rev = 0; fb->bold = 0;
				}
				for (int i = 0; i < ncnt; i++) {
					int c = nums[i];
					if (c == 0) { fb->fg = FB_COL_GRAY; fb->bg = FB_COL_BG; fb->rev = 0; fb->bold = 0; }
					else if (c == 1) { fb->bold = 1; }
					else if (c == 7) { fb->rev = 1; }
					else if (c >= 30 && c <= 37) { fb->fg = ansi_to_pal(c, fb->bold); }
				}
			}
			continue;
		}

		unsigned char ch = *p++;
		if (ch == '\r') {
			fb->cur_c = left_pad;
			in_bar = 0;
			continue;
		}
		if (ch == '\n') {
			fb->cur_r++;
			fb->cur_c = left_pad;
			in_bar = 0;
			continue;
		}
		if (fb->cur_r >= 0 && fb->cur_r < FPGA_FB_ROWS &&
		    fb->cur_c >= 0 && fb->cur_c < FPGA_FB_COLS) {
			uint8_t fg = fb->rev ? FB_COL_BG    : fb->fg;
			uint8_t bg = fb->rev ? FB_COL_BCYAN : fb->bg;
			uint8_t glyph = (ch >= 0x20 && ch <= 0x7E) ? ch : ' ';

			// Prettify progress bars "[###...]" and horizontal dividers
			if (ch == '[' && (*p == '#' || *p == '.')) {
				in_bar = 1;
			} else if (ch == ']' && in_bar) {
				in_bar = 0;
			} else if (in_bar && ch == '#') {
				glyph = FB_GLYPH_FULL;
				fg = FB_COL_BGREEN;
			} else if (in_bar && ch == '.') {
				glyph = FB_GLYPH_LIGHT;
				fg = FB_COL_DKGRAY;
			} else if (ch == '=' && !fb->rev && p[0] == '=' && p[1] == '=') {
				glyph = FB_GLYPH_DHLINE;
			} else if (ch == '=' && !fb->rev && fb->cur_c > left_pad &&
			           (fb->cells[fb->cur_r][fb->cur_c - 1] & 0x7FU) == FB_GLYPH_DHLINE) {
				glyph = FB_GLYPH_DHLINE;
			} else if (ch == '-' && !fb->rev && p[0] == '-' && p[1] == '-') {
				glyph = FB_GLYPH_HLINE;
				fg = FB_COL_DKGRAY;
			} else if (ch == '-' && !fb->rev && fb->cur_c > left_pad &&
			           (fb->cells[fb->cur_r][fb->cur_c - 1] & 0x7FU) == FB_GLYPH_HLINE) {
				glyph = FB_GLYPH_HLINE;
				fg = FB_COL_DKGRAY;
			}

			fb->cells[fb->cur_r][fb->cur_c] = make_cell(glyph, fg, bg);
		}
		fb->cur_c++;
	}
}

void fpga_fb_present(const fpga_fb_t *fb, accel_backend_t *accel) {
	if (!fb || !accel || !accel->fpga_has_video) return;
	accel_video_write(accel, &fb->cells[0][0]);
}

void fpga_fb_show_cli_progress(accel_backend_t *accel,
                               const char *mode_title,
                               size_t disc_idx, size_t disc_total,
                               const char *disc_name,
                               const char *subtitle,
                               const char *phase,
                               uint32_t done, uint32_t total,
                               const chd_telemetry_t *t) {
	if (!accel || !accel->fpga_has_video) return;

	fpga_fb_t fb;
	fpga_fb_clear(&fb);

	double pct = (total > 0) ? (100.0 * (double)done / (double)total) : 0.0;
	uint64_t conv_ns = t->disk_read_ns + t->prep_ecc_ns + t->sha1_arm_ns +
	                   t->zstd_arm_ns + t->flac_arm_ns + t->fpga_wait_ns +
	                   t->disk_write_ns;
	if (conv_ns == 0) conv_ns = 1;

	double dom_pct = 0.0;
	const char *dom = telemetry_bottleneck_label(t, &dom_pct);

	double rd_p = 100.0 * (double)t->disk_read_ns  / (double)conv_ns;
	double wr_p = 100.0 * (double)t->disk_write_ns / (double)conv_ns;
	double zs_p = 100.0 * (double)t->zstd_arm_ns   / (double)conv_ns;
	double fl_p = 100.0 * (double)t->flac_arm_ns   / (double)conv_ns;
	double sh_p = 100.0 * (double)t->sha1_arm_ns   / (double)conv_ns;
	double ec_p = 100.0 * (double)t->prep_ecc_ns   / (double)conv_ns;
	double fp_p = 100.0 * (double)t->fpga_wait_ns  / (double)conv_ns;
	uint64_t ddr_ns = t->fpga_ddr_wr_ns + t->fpga_ddr_rd_ns;
	double fd_p = 100.0 * (double)ddr_ns           / (double)conv_ns;
	double fz_p = 100.0 * (double)t->fpga_zstd_ns  / (double)conv_ns;
	double fs_p = 100.0 * (double)t->fpga_sha1_ns  / (double)conv_ns;
	double ff_p = 100.0 * (double)t->fpga_flac_ns  / (double)conv_ns;

	int is_verify = (phase && strcmp(phase, "VERIFYING") == 0);
	uint64_t elapsed_ns = is_verify ? t->verify_ns : conv_ns;
	double done_mb = (double)done * ((double)t->raw_bytes_in / (double)(total ? total : 1)) / (1024.0 * 1024.0);
	double speed   = (elapsed_ns > 1000000ULL) ? (done_mb / ((double)elapsed_ns / 1e9)) : 0.0;

	fpga_fb_hline(&fb, 1, 4, 72, FB_COL_BCYAN, FB_COL_BG, FB_GLYPH_DHLINE);
	if (accel->fpga_has_zstd || accel->fpga_has_sha1 || accel->fpga_has_flac) {
		fpga_fb_printf(&fb, 2, 6, FB_COL_BCYAN, FB_COL_BG,
		               "%s  |  FPGA v%u.%u (%s%s%s)",
		               mode_title ? mode_title : "MiSTer CHD Accelerator",
		               accel->fpga_ver_maj, accel->fpga_ver_min,
		               accel->fpga_has_zstd ? "Zstd" : "",
		               accel->fpga_has_flac ? "+FLAC" : "",
		               accel->fpga_has_sha1 ? "+SHA1" : "");
	} else {
		fpga_fb_printf(&fb, 2, 6, FB_COL_BYELLOW, FB_COL_BG,
		               "%s  |  ARM Software Mode (FPGA Idle)",
		               mode_title ? mode_title : "MiSTer CHD Accelerator");
	}
	fpga_fb_hline(&fb, 3, 4, 72, FB_COL_BCYAN, FB_COL_BG, FB_GLYPH_DHLINE);

	fpga_fb_printf(&fb, 4, 6, FB_COL_GRAY, FB_COL_BG, "Disc [%zu/%zu] :", disc_idx + 1, disc_total ? disc_total : 1);
	fpga_fb_printf(&fb, 4, 20, FB_COL_WHITE, FB_COL_BG, "%.54s", disc_name ? disc_name : "");

	if (subtitle && subtitle[0]) {
		fpga_fb_printf(&fb, 5, 6, FB_COL_GRAY, FB_COL_BG, "Details    :");
		fpga_fb_printf(&fb, 5, 20, FB_COL_BCYAN, FB_COL_BG, "%.54s", subtitle);
	}

	fpga_fb_printf(&fb, 7, 6, FB_COL_GRAY, FB_COL_BG, "Phase      :");
	fpga_fb_printf(&fb, 7, 20, FB_COL_BGREEN, FB_COL_BG, "%-12s", phase ? phase : "");
	fpga_fb_printf(&fb, 7, 36, FB_COL_GRAY, FB_COL_BG, "Speed :");
	fpga_fb_printf(&fb, 7, 44, FB_COL_BYELLOW, FB_COL_BG, "%6.2f MiB/s", speed);

	fpga_fb_printf(&fb, 8, 6, FB_COL_GRAY, FB_COL_BG, "Progress   :");
	fpga_fb_bar(&fb, 8, 20, 38, pct, FB_COL_BGREEN, FB_COL_DKGRAY);
	fpga_fb_printf(&fb, 8, 60, FB_COL_WHITE, FB_COL_BG, "%5.1f%%", pct);
	fpga_fb_printf(&fb, 9, 20, FB_COL_DKGRAY, FB_COL_BG, "Hunks: %u / %u", done, total);

	fpga_fb_hline(&fb, 11, 4, 72, FB_COL_DKGRAY, FB_COL_BG, FB_GLYPH_HLINE);
	fpga_fb_printf(&fb, 12, 6, FB_COL_BYELLOW, FB_COL_BG,
	               "LIVE BOTTLENECK : %-14s (%4.1f%% of conversion time)", dom, dom_pct);
	fpga_fb_hline(&fb, 13, 4, 72, FB_COL_DKGRAY, FB_COL_BG, FB_GLYPH_HLINE);

	const char *names[11] = {
		"Disk Read", "Disk Write", "ARM Zstd", "ARM FLAC", "ARM SHA-1", "ARM ECC", "FPGA Wait",
		" - DDR Copy", " - HW Zstd", " - HW SHA-1", " - HW FLAC"
	};
	double pcts[11] = { rd_p, wr_p, zs_p, fl_p, sh_p, ec_p, fp_p, fd_p, fz_p, fs_p, ff_p };
	double secs[11] = {
		(double)t->disk_read_ns  / 1e9, (double)t->disk_write_ns / 1e9,
		(double)t->zstd_arm_ns   / 1e9, (double)t->flac_arm_ns   / 1e9,
		(double)t->sha1_arm_ns   / 1e9, (double)t->prep_ecc_ns   / 1e9,
		(double)t->fpga_wait_ns  / 1e9,
		(double)ddr_ns           / 1e9, (double)t->fpga_zstd_ns  / 1e9,
		(double)t->fpga_sha1_ns  / 1e9, (double)t->fpga_flac_ns  / 1e9
	};
	uint8_t cols[11] = {
		FB_COL_BCYAN, FB_COL_BBLUE, FB_COL_BYELLOW, FB_COL_BMAGENTA, FB_COL_YELLOW, FB_COL_GRAY, FB_COL_BGREEN,
		FB_COL_CYAN, FB_COL_GREEN, FB_COL_YELLOW, FB_COL_MAGENTA
	};

	int nbars = (t->fpga_wait_ns > 0) ? 11 : 7;
	for (int i = 0; i < nbars; i++) {
		int row = 14 + i;
		fpga_fb_printf(&fb, row, 6, (i >= 7) ? FB_COL_DKGRAY : FB_COL_GRAY, FB_COL_BG, "%-11s:", names[i]);
		fpga_fb_bar(&fb, row, 20, 34, pcts[i], cols[i], FB_COL_DKGRAY);
		fpga_fb_printf(&fb, row, 56, FB_COL_WHITE, FB_COL_BG, "%5.1f%% (%5.1fs)", pcts[i], secs[i]);
	}

	fpga_fb_hline(&fb, 26, 4, 72, FB_COL_BCYAN, FB_COL_BG, FB_GLYPH_DHLINE);
	fpga_fb_printf(&fb, 27, 6, FB_COL_GRAY, FB_COL_BG,
	               "Cancel : Ctrl-C  or  MiSTer Core OSD -> Cancel Running Job");
	fpga_fb_present(&fb, accel);
}

void fpga_fb_show_cli_done(accel_backend_t *accel,
                           const char *mode_title,
                           const char *disc_name,
                           const char *out_path,
                           const chd_telemetry_t *t,
                           int ok, const char *err_msg) {
	if (!accel || !accel->fpga_has_video) return;

	fpga_fb_t fb;
	fpga_fb_clear(&fb);

	fpga_fb_hline(&fb, 3, 4, 72, FB_COL_BCYAN, FB_COL_BG, FB_GLYPH_DHLINE);
	fpga_fb_printf(&fb, 4, 6, ok ? FB_COL_BGREEN : FB_COL_BRED, FB_COL_BG,
	               "%s — %s", mode_title ? mode_title : "MiSTer CHD", ok ? "COMPLETE & VERIFIED!" : "FAILED");
	fpga_fb_hline(&fb, 5, 4, 72, FB_COL_BCYAN, FB_COL_BG, FB_GLYPH_DHLINE);

	fpga_fb_printf(&fb, 8,  6, FB_COL_GRAY, FB_COL_BG, "Disc   :");
	fpga_fb_printf(&fb, 8,  16, FB_COL_WHITE, FB_COL_BG, "%.58s", disc_name ? disc_name : "");

	if (ok && t) {
		double in_mb  = (double)t->raw_bytes_in  / (1024.0 * 1024.0);
		double out_mb = (double)t->chd_bytes_out / (1024.0 * 1024.0);
		double ratio  = (in_mb > 0.0) ? (100.0 * out_mb / in_mb) : 0.0;
		double wall_s = (double)(t->end_ns - t->start_ns) / 1e9;
		fpga_fb_printf(&fb, 10, 6, FB_COL_GRAY, FB_COL_BG, "Saved  :");
		fpga_fb_printf(&fb, 10, 16, FB_COL_BCYAN, FB_COL_BG, "%.58s", out_path ? out_path : "");
		fpga_fb_printf(&fb, 12, 6, FB_COL_GRAY, FB_COL_BG, "Size   :");
		fpga_fb_printf(&fb, 12, 16, FB_COL_BYELLOW, FB_COL_BG, "%.2f MiB -> %.2f MiB (%.1f%% of raw)", in_mb, out_mb, ratio);
		fpga_fb_printf(&fb, 14, 6, FB_COL_GRAY, FB_COL_BG, "Time   :");
		fpga_fb_printf(&fb, 14, 16, FB_COL_BGREEN, FB_COL_BG, "%.1fs total (verify %.1fs)", wall_s, (double)t->verify_ns / 1e9);
	} else {
		fpga_fb_printf(&fb, 10, 6, FB_COL_BRED, FB_COL_BG, "Error  : %.60s", err_msg ? err_msg : "Unknown error");
	}
	fpga_fb_hline(&fb, 20, 4, 72, FB_COL_BCYAN, FB_COL_BG, FB_GLYPH_DHLINE);
	fpga_fb_present(&fb, accel);
}
