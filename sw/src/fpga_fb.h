#ifndef CHD_ACCEL_FPGA_FB_H
#define CHD_ACCEL_FPGA_FB_H

#include <stddef.h>
#include <stdint.h>

#include "accel_backend.h"
#include "telemetry.h"

#define FPGA_FB_COLS  80
#define FPGA_FB_ROWS  30
#define FPGA_FB_CELLS (FPGA_FB_COLS * FPGA_FB_ROWS)

// Custom UI glyphs in fpga/rtl/font8x16_rom.sv
#define FB_GLYPH_FULL   0x01
#define FB_GLYPH_MED    0x02
#define FB_GLYPH_LIGHT  0x03
#define FB_GLYPH_DHLINE 0x04
#define FB_GLYPH_HLINE  0x05
#define FB_GLYPH_VLINE  0x06
#define FB_GLYPH_ARROW  0x0B

// 4-bit palette indices matching fpga/rtl/status_video.sv
enum {
	FB_COL_BG       = 0,
	FB_COL_RED      = 1,
	FB_COL_GREEN    = 2,
	FB_COL_YELLOW   = 3,
	FB_COL_BLUE     = 4,
	FB_COL_MAGENTA  = 5,
	FB_COL_CYAN     = 6,
	FB_COL_GRAY     = 7,
	FB_COL_DKGRAY   = 8,
	FB_COL_BRED     = 9,
	FB_COL_BGREEN   = 10,
	FB_COL_BYELLOW  = 11,
	FB_COL_BBLUE    = 12,
	FB_COL_BMAGENTA = 13,
	FB_COL_BCYAN    = 14,
	FB_COL_WHITE    = 15
};

typedef struct {
	uint16_t cells[FPGA_FB_ROWS][FPGA_FB_COLS] __attribute__((aligned(32)));
	int      cur_r;
	int      cur_c;
	uint8_t  fg;
	uint8_t  bg;
	int      rev;
	int      bold;
} fpga_fb_t;

void fpga_fb_clear(fpga_fb_t *fb);
void fpga_fb_puts(fpga_fb_t *fb, int row, int col, uint8_t fg, uint8_t bg, const char *s);
void fpga_fb_hline(fpga_fb_t *fb, int row, int col, int len, uint8_t fg, uint8_t bg, uint8_t glyph);
void fpga_fb_bar(fpga_fb_t *fb, int row, int col, int width, double pct, uint8_t fg_fill, uint8_t fg_empty);

// Parse an ANSI terminal buffer (from TUI screen output) into the 80x30 cell grid,
// auto-prettifying === / --- dividers and [###...] progress bars with hardware glyphs!
void fpga_fb_write_ansi(fpga_fb_t *fb, const char *ansi_text);

// Push the 80x30 framebuffer to Cyclone V FPGA HDMI/CRT hardware (no-op if not v1.1+ FPGA)
void fpga_fb_present(const fpga_fb_t *fb, accel_backend_t *accel);

// Render a full-screen 80x30 live CLI / Rip dashboard directly onto HDMI/CRT!
void fpga_fb_show_cli_progress(accel_backend_t *accel,
                               const char *mode_title,
                               size_t disc_idx, size_t disc_total,
                               const char *disc_name,
                               const char *subtitle,
                               const char *phase,
                               uint32_t done, uint32_t total,
                               const chd_telemetry_t *t);

void fpga_fb_show_cli_done(accel_backend_t *accel,
                           const char *mode_title,
                           const char *disc_name,
                           const char *out_path,
                           const chd_telemetry_t *t,
                           int ok, const char *err_msg);

#endif
