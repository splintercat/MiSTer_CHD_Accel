#define _GNU_SOURCE
#include "tui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "cd_ripper.h"
#include "cue_parser.h"
#include "disc_id.h"
#include "fpga_fb.h"
#include "telemetry.h"

#define CHD_BUSY_FLAG_PATH    "/var/run/chd_accel.busy"
#define CHD_WATCHER_OFF_PATH  "/media/fat/Scripts/.chd_accel/disable_watcher"
#define MISTER_CORENAME_PATH  "/tmp/CORENAME"
#define OSD_OPTION_MASK       0x3FDFAEFEU // masks momentary reset/trigger/cancel bits [0],[8],[12],[14],[21] & [31:30]

static char s_reload_notice[96] = {0};

static volatile sig_atomic_t s_got_signal = 0;

static void tui_sig_handler(int sig) {
	(void)sig;
	s_got_signal = 1;
}

static uint64_t tui_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

// ============================================================================
// Dual-Output TUI Buffer: mirrors every screen to BOTH stdout AND Cyclone V
// FPGA 80x30 Hardware HDMI/CRT Text Framebuffer!
// ============================================================================

static accel_backend_t *s_tui_accel = NULL;
static fpga_fb_t        s_fpga_fb;
static char             s_scr_buf[8192];
static size_t           s_scr_len = 0;
static int              s_stdout_tty = 1;

static void tui_clear(void) {
	s_scr_len = 0;
	s_scr_buf[0] = '\0';
}

static void tui_printf(const char *fmt, ...) {
	if (s_scr_len + 1 >= sizeof(s_scr_buf)) return;
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(s_scr_buf + s_scr_len, sizeof(s_scr_buf) - s_scr_len, fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t avail = sizeof(s_scr_buf) - 1 - s_scr_len;
		s_scr_len += ((size_t)n < avail) ? (size_t)n : avail;
	}
}

static void tui_draw_bar(double pct, int width) {
	if (pct < 0.0) pct = 0.0;
	if (pct > 100.0) pct = 100.0;
	int filled = (int)((pct / 100.0) * (double)width + 0.5);
	tui_printf("[");
	for (int i = 0; i < width; i++) {
		tui_printf("%c", i < filled ? '#' : '.');
	}
	tui_printf("]");
}

static void tui_print_report(const char *label, const chd_telemetry_t *t) {
	char tmp[4096];
	memset(tmp, 0, sizeof(tmp));
	FILE *mf = fmemopen(tmp, sizeof(tmp) - 1, "w");
	if (mf) {
		telemetry_print_report(mf, label, t);
		fclose(mf);
		tui_printf("%s", tmp);
	}
}

static void tui_flush(void) {
	if (s_stdout_tty) {
		printf("\033[2J\033[H");
		fwrite(s_scr_buf, 1, s_scr_len, stdout);
		fflush(stdout);
	}

	if (s_tui_accel && s_tui_accel->fpga_has_video) {
		fpga_fb_write_ansi(&s_fpga_fb, s_scr_buf);
		fpga_fb_present(&s_fpga_fb, s_tui_accel);
	}
}

// ============================================================================
// MiSTer Core OSD Synchronization & Core-Daemon Lifecycle Helpers
// ============================================================================

static void set_default_convert_dir(char *out, size_t out_sz, int mode) {
	struct stat st;
	if (mode == 1) {
		if (stat("/media/usb0/games", &st) == 0 && S_ISDIR(st.st_mode))
			snprintf(out, out_sz, "/media/usb0/games");
		else
			snprintf(out, out_sz, "/media/usb0");
		return;
	}
	if (mode == 2) {
		if (stat("/media/fat/games", &st) == 0 && S_ISDIR(st.st_mode))
			snprintf(out, out_sz, "/media/fat/games");
		else
			snprintf(out, out_sz, "/media/fat");
		return;
	}
	// mode == 0: MiSTer Auto default
	if (stat("/media/usb0/games", &st) == 0 && S_ISDIR(st.st_mode))
		snprintf(out, out_sz, "/media/usb0/games");
	else if (stat("/media/fat/games", &st) == 0 && S_ISDIR(st.st_mode))
		snprintf(out, out_sz, "/media/fat/games");
	else if (stat("/media/fat", &st) == 0 && S_ISDIR(st.st_mode))
		snprintf(out, out_sz, "/media/fat");
	else
		snprintf(out, out_sz, ".");
}

void tui_apply_osd_bits(chd_app_config_t *cfg, uint32_t osd, uint32_t prev_osd,
                        int initial, int *need_rescan_out) {
	uint32_t diff = initial ? 0x3FFFFFFFU : (osd ^ prev_osd);

	// P1O[2:1]: Rip Drive (0=MiSTer Auto, 1=USB0, 2=SD fat)
	if (diff & 0x00000006U) {
		uint32_t drv_sel = (osd >> 1) & 0x03U;
		if (!initial || (drv_sel != 0U && cfg->rip_dest_mode == RIP_DEST_MISTER_AUTO)) {
			if (drv_sel == 0U) {
				cfg->rip_dest_mode = RIP_DEST_MISTER_AUTO;
			} else if (drv_sel == 1U) {
				cfg->rip_dest_mode = RIP_DEST_DRIVE;
				snprintf(cfg->rip_drive_root, sizeof(cfg->rip_drive_root), "/media/usb0");
			} else if (drv_sel == 2U) {
				cfg->rip_dest_mode = RIP_DEST_DRIVE;
				snprintf(cfg->rip_drive_root, sizeof(cfg->rip_drive_root), "/media/fat");
			}
		}
	}

	// O[3]: Audio Codec (0=FLAC, 1=Zstd)
	if (diff & (1U << 3)) {
		if (!initial || (osd & (1U << 3))) {
			cfg->opts.audio_codec = (osd & (1U << 3)) ? AUDIO_CODEC_ZSTD : AUDIO_CODEC_FLAC;
		}
	}

	// O[4]: Hunk Size (0=8 frames, 1=4 frames)
	if (diff & (1U << 4)) {
		if (!initial || (osd & (1U << 4))) {
			cfg->opts.frames_per_hunk = (osd & (1U << 4)) ? 4U : 8U;
		}
	}

	// P1O[5]: Eject After Rip (0=Off, 1=On)
	if (diff & (1U << 5)) {
		if (!initial || (osd & (1U << 5))) {
			cfg->rip_eject = (osd & (1U << 5)) ? 1 : 0;
		}
	}

	// P2O[6]: Delete Originals (0=Off, 1=On)
	if (diff & (1U << 6)) {
		if (!initial || (osd & (1U << 6))) {
			cfg->opts.delete_originals = (osd & (1U << 6)) ? 1 : 0;
		}
	}

	// P1O[7]: Redump Lookup (0=On -> offline=0, 1=Off -> offline=1)
	if (diff & (1U << 7)) {
		if (!initial || (osd & (1U << 7))) {
			cfg->rip_offline = (osd & (1U << 7)) ? 1 : 0;
		}
	}

	// P2O[10:9]: Convert Source (0=MiSTer Auto, 1=USB0, 2=SD fat)
	if (diff & 0x00000600U) {
		uint32_t src_sel = (osd >> 9) & 0x03U;
		if (!initial || src_sel != 0U) {
			if (src_sel <= 2U) {
				set_default_convert_dir(cfg->target_dir, sizeof(cfg->target_dir), (int)src_sel);
				if (need_rescan_out) *need_rescan_out = 1;
			}
		}
	}

	// P2O[11]: Recursive Scan (0=On -> recursive=1, 1=Off -> recursive=0)
	if (diff & (1U << 11)) {
		if (!initial || (osd & (1U << 11))) {
			cfg->recursive = (osd & (1U << 11)) ? 0 : 1;
			if (need_rescan_out) *need_rescan_out = 1;
		}
	}

	// O[13]: Engine (0=FPGA Accel, 1=ARM Software)
	if (diff & (1U << 13)) {
		if (!initial || (osd & (1U << 13))) {
			cfg->force_sw = (osd & (1U << 13)) ? 1 : 0;
		}
	}

	// Legacy O[15]: Compression (pre-v1.9 fallback only when v1.9 O[29:22] bits are zero)
	if ((diff & (1U << 15)) && ((osd & 0x3FC00000U) == 0U)) {
		if (!initial || (osd & (1U << 15))) {
			chd_comp_mode_apply(&cfg->opts, (osd & (1U << 15)) ? COMP_MODE_FAST : COMP_MODE_HIGH);
		}
	}

	// P3O[17:16]: Extract Source (0=MiSTer Auto, 1=USB0, 2=SD fat)
	if (diff & 0x00030000U) {
		uint32_t ext_sel = (osd >> 16) & 0x03U;
		if (!initial || ext_sel != 0U) {
			if (ext_sel <= 2U) {
				set_default_convert_dir(cfg->extract_dir, sizeof(cfg->extract_dir), (int)ext_sel);
				if (need_rescan_out) *need_rescan_out = 1;
			}
		}
	}

	// P3O[19:18]: Extract Format (0=BIN+CUE, 1=Split BIN, 2=ISO auto)
	if (diff & 0x000C0000U) {
		uint32_t fmt_sel = (osd >> 18) & 0x03U;
		if (!initial || fmt_sel != 0U) {
			if (fmt_sel == 0U)      cfg->extract_opts.format = EXTRACT_FMT_CUE_SINGLE;
			else if (fmt_sel == 1U) cfg->extract_opts.format = EXTRACT_FMT_CUE_SPLIT;
			else if (fmt_sel == 2U) cfg->extract_opts.format = EXTRACT_FMT_ISO;
		}
	}

	// P3O[20]: Delete Source CHD (0=Off, 1=On Verified)
	if (diff & (1U << 20)) {
		if (!initial || (osd & (1U << 20))) {
			cfg->extract_opts.delete_chd = (osd & (1U << 20)) ? 1 : 0;
		}
	}

	// v1.9 O[24:22]: Unified Compression Mode (0=High,1=Fast,2=Ultra SDRAM,3=Hybrid,4=Archival,5=Max)
	int osd_comp_changed = 0;
	if (diff & 0x01C00000U) {
		uint32_t cm = (osd >> 22) & 0x07U;
		if (cm < (uint32_t)COMP_MODE_COUNT) {
			if (!initial || cm != 0U) {
				chd_comp_mode_apply(&cfg->opts, (chd_comp_mode_t)cm);
				osd_comp_changed = 1;
			}
		}
	}

	// v1.9 O[29:25]: Zstd Level (0=6 Auto, 1..19 = L1..L19)
	// Directly adjusting Zstd Level auto-switches Compression Mode to Hybrid!
	if (diff & 0x3E000000U) {
		uint32_t lv = (osd >> 25) & 0x1FU;
		if (!initial) {
			int new_lvl = (lv == 0U) ? 6 : (lv > 19U ? 19 : (int)lv);
			if (!osd_comp_changed) {
				chd_comp_level_apply(&cfg->opts, new_lvl);
			} else {
				cfg->opts.zstd_level = new_lvl;
			}
		} else if (lv >= 1U && lv <= 19U && !osd_comp_changed) {
			chd_comp_level_apply(&cfg->opts, (int)lv);
		}
	}
}

static int tui_daemon_should_exit(const chd_app_config_t *cfg, accel_backend_t *accel) {
	if (s_got_signal) return 1;
	if (!cfg->core_daemon) return 0;

	if (access(CHD_BUSY_FLAG_PATH, F_OK) == 0) return 1;
	if (access(CHD_WATCHER_OFF_PATH, F_OK) == 0) return 1;

	FILE *f = fopen(MISTER_CORENAME_PATH, "r");
	if (f) {
		char line[64] = {0};
		if (fgets(line, sizeof(line), f)) {
			size_t n = strlen(line);
			while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) {
				line[--n] = '\0';
			}
			if (strcmp(line, "CHDAccel") != 0) {
				fclose(f);
				return 1;
			}
		}
		fclose(f);
	}

	if (accel && accel->fpga_detected && !accel_fpga_alive(accel)) {
		return 1;
	}
	return 0;
}

// ============================================================================
// Input abstraction: keyboard (termios) + Linux evdev gamepads (SuperStation)
// ============================================================================

typedef enum {
	NAV_NONE = 0,
	NAV_UP,
	NAV_DOWN,
	NAV_LEFT,
	NAV_RIGHT,
	NAV_PGUP,
	NAV_PGDN,
	NAV_SELECT,
	NAV_BACK,
	NAV_QUIT,
	NAV_OSD_CHANGED,
	NAV_OSD_TRIG_RIP,
	NAV_OSD_TRIG_CONV,
	NAV_OSD_TRIG_EXTRACT,
	NAV_DAEMON_EXIT
} nav_key_t;

#define MAX_EVDEV_FDS 12

typedef struct {
	int            ev_fds[MAX_EVDEV_FDS];
	ino_t          ev_inos[MAX_EVDEV_FDS];
	int            num_ev;
	int            use_fpga_pad; // 1 on FPGA v1.3+ (uses hps_io joystick/ps2_key + tty stdin)
	struct termios orig_term;
	int            term_raw;
	int            stdin_is_tty;
	int            hat_x;
	int            hat_y;
	int            ana_x;
	int            ana_y;
	uint64_t       last_ev_rescan_ms;
	uint32_t       last_osd;
	int            osd_valid;
	int            osd_push_pending;
	uint32_t       osd_pushed_val;
	uint64_t       osd_push_until_ms;
	uint64_t       osd_quiet_until_ms;
	nav_key_t      pad_hold_dir;
	uint64_t       pad_repeat_next_ms;
} input_ctx_t;

static uint32_t tui_pack_osd_bits(const chd_app_config_t *cfg, uint32_t base_osd) {
	uint32_t v = base_osd & OSD_OPTION_MASK;
	// Clear all shared option bitfields before repacking from cfg
	v &= ~((3U << 1) | (1U << 3) | (1U << 4) | (1U << 5) |
	       (1U << 6) | (1U << 7) | (3U << 9) | (1U << 11) | (1U << 13) |
	       (1U << 15) | (3U << 16) | (3U << 18) | (1U << 20) |
	       (7U << 22) | (0x1FU << 25));

	// P1O[2:1]: Rip Drive (0=MiSTer Auto, 1=USB0, 2=SD fat)
	if (cfg->rip_dest_mode == RIP_DEST_DRIVE) {
		if (strcmp(cfg->rip_drive_root, "/media/usb0") == 0)     v |= (1U << 1);
		else if (strcmp(cfg->rip_drive_root, "/media/fat") == 0) v |= (2U << 1);
	}
	// O[3]: Audio Codec (0=FLAC, 1=Zstd)
	if (cfg->opts.audio_codec == AUDIO_CODEC_ZSTD) v |= (1U << 3);
	// O[4]: Hunk Size (0=8 frames, 1=4 frames)
	if (cfg->opts.frames_per_hunk == 4U)           v |= (1U << 4);
	// P1O[5]: Eject After Rip (0=Off, 1=On)
	if (cfg->rip_eject)                            v |= (1U << 5);
	// P2O[6]: Delete Originals (0=Off, 1=On)
	if (cfg->opts.delete_originals)                v |= (1U << 6);
	// P1O[7]: Redump Lookup (0=On, 1=Off)
	if (cfg->rip_offline)                          v |= (1U << 7);
	// P2O[10:9]: Convert Source (0=MiSTer Auto, 1=USB0, 2=SD fat)
	if (strcmp(cfg->target_dir, "/media/usb0/games") == 0 ||
	    strcmp(cfg->target_dir, "/media/usb0") == 0) {
		v |= (1U << 9);
	} else if (strcmp(cfg->target_dir, "/media/fat/games") == 0 ||
	           strcmp(cfg->target_dir, "/media/fat") == 0) {
		v |= (2U << 9);
	}
	// P2O[11]: Recursive Scan (0=On, 1=Off)
	if (!cfg->recursive)                           v |= (1U << 11);
	// O[13]: Engine (0=FPGA Accel, 1=ARM Software)
	if (cfg->force_sw)                             v |= (1U << 13);
	// O[15]: Compression (0=High/L6, 1=Fast/L3)
	if (!cfg->opts.high_comp)                      v |= (1U << 15);
	// P3O[17:16]: Extract Source (0=MiSTer Auto, 1=USB0, 2=SD fat)
	if (strcmp(cfg->extract_dir, "/media/usb0/games") == 0 ||
	    strcmp(cfg->extract_dir, "/media/usb0") == 0) {
		v |= (1U << 16);
	} else if (strcmp(cfg->extract_dir, "/media/fat/games") == 0 ||
	           strcmp(cfg->extract_dir, "/media/fat") == 0) {
		v |= (2U << 16);
	}
	// P3O[19:18]: Extract Format (0=BIN+CUE, 1=Split BIN, 2=ISO auto)
	if (cfg->extract_opts.format == EXTRACT_FMT_CUE_SPLIT) v |= (1U << 18);
	else if (cfg->extract_opts.format == EXTRACT_FMT_ISO)  v |= (2U << 18);
	// P3O[20]: Delete Source CHD (0=Off, 1=On Verified)
	if (cfg->extract_opts.delete_chd)                      v |= (1U << 20);
	// v1.9 O[24:22]: Compression Mode (0..5)
	v |= (((uint32_t)cfg->opts.comp_mode & 0x07U) << 22);
	// v1.9 O[29:25]: Zstd Level (1..19)
	{
		uint32_t lv = (cfg->opts.zstd_level >= 1 && cfg->opts.zstd_level <= 19)
		                  ? (uint32_t)cfg->opts.zstd_level : 6U;
		v |= ((lv & 0x1FU) << 25);
	}

	return (v & OSD_OPTION_MASK);
}

static void tui_push_osd(input_ctx_t *in, const chd_app_config_t *cfg, accel_backend_t *accel) {
	if (!accel || !accel->fpga_has_video || !accel_fpga_alive(accel)) return;
	uint32_t packed = tui_pack_osd_bits(cfg, in->last_osd);
	if (accel_write_osd(accel, packed) == 0) {
		in->osd_push_pending  = 1;
		in->osd_pushed_val    = packed;
		in->osd_push_until_ms = tui_now_ms() + 800ULL;
	}
}

// Synchronize accel backend & hot-reload chd_accel.rbf <-> chd_accel_sdram.rbf when needed
static void tui_sync_comp_backend(input_ctx_t *in, chd_app_config_t *cfg,
                                  accel_backend_t *accel, int push_osd) {
	s_reload_notice[0] = '\0';
	if (accel) {
		if (!cfg->force_sw && accel->fpga_detected) {
			int want_sdram = (cfg->opts.comp_mode == COMP_MODE_ULTRA_SDRAM) ? 1 : 0;
			int have_sdram = (accel->fpga_flags & 0x80U) ? 1 : 0;
			if (want_sdram != have_sdram) {
				tui_clear();
				tui_printf("\033[1;36m====================================================================\033[0m\n");
				tui_printf("\033[1;36m  Reloading Cyclone V FPGA Core...\033[0m\n");
				tui_printf("\033[1;36m====================================================================\033[0m\n");
				tui_printf("\n  Loading %s...\n",
				           want_sdram ? "chd_accel_sdram.rbf (64K x 16-deep SDRAM chains)"
				                      : "chd_accel.rbf (Standard M10K core)");
				tui_printf("  Running hardware SDRAM boot self-test & restoring settings...\n");
				tui_flush();

				char msg[160] = {0};
				int rc = accel_reload_bitstream(accel, want_sdram, msg, sizeof(msg));
				if (rc != 0 && want_sdram) {
					chd_comp_mode_apply(&cfg->opts, COMP_MODE_HIGH);
					snprintf(s_reload_notice, sizeof(s_reload_notice), "%s",
					         msg[0] ? msg : "SDRAM core unavailable -> using High (L6)");
				} else if (msg[0]) {
					snprintf(s_reload_notice, sizeof(s_reload_notice), "%s", msg);
				}
			}
		}
		accel->high_comp  = cfg->opts.high_comp;
		accel->zstd_level = cfg->opts.zstd_level;
		accel_set_modes(accel, cfg->force_sw, chd_comp_mode_is_hybrid(cfg->opts.comp_mode));
	}
	if (push_osd && in) {
		tui_push_osd(in, cfg, accel);
	}
}

static void input_drain(input_ctx_t *in) {
	if (in->stdin_is_tty) {
		unsigned char c;
		while (read(STDIN_FILENO, &c, 1) == 1) {}
	}
	for (int i = 0; i < in->num_ev; i++) {
		struct input_event ev;
		while (read(in->ev_fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {}
	}
}

static void input_close_evdev(input_ctx_t *in) {
	for (int i = 0; i < in->num_ev; i++) {
		close(in->ev_fds[i]);
	}
	in->num_ev = 0;
}

static void input_rescan_evdev(input_ctx_t *in, int force) {
	if (in->use_fpga_pad) return;
	uint64_t now = tui_now_ms();
	if (!force && (now - in->last_ev_rescan_ms) < 1500ULL) return;
	in->last_ev_rescan_ms = now;

	// Check if current /dev/input/event* inode set differs from open fds (handles wireless reconnects!)
	ino_t cur_inos[MAX_EVDEV_FDS];
	int cur_cnt = 0;
	DIR *d = opendir("/dev/input");
	if (!d) return;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL && cur_cnt < MAX_EVDEV_FDS) {
		if (strncmp(ent->d_name, "event", 5) != 0) continue;
		char path[300];
		snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
		struct stat st;
		if (stat(path, &st) == 0) {
			cur_inos[cur_cnt++] = st.st_ino;
		}
	}
	closedir(d);

	int same = (!force && cur_cnt == in->num_ev);
	if (same) {
		for (int i = 0; i < cur_cnt; i++) {
			int found = 0;
			for (int j = 0; j < in->num_ev; j++) {
				if (in->ev_inos[j] == cur_inos[i]) { found = 1; break; }
			}
			if (!found) { same = 0; break; }
		}
	}
	if (same) return;

	input_close_evdev(in);
	d = opendir("/dev/input");
	if (!d) return;
	while ((ent = readdir(d)) != NULL && in->num_ev < MAX_EVDEV_FDS) {
		if (strncmp(ent->d_name, "event", 5) != 0) continue;
		char path[300];
		snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
		struct stat st;
		if (stat(path, &st) != 0) continue;
		int fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd >= 0) {
			in->ev_fds[in->num_ev]  = fd;
			in->ev_inos[in->num_ev] = st.st_ino;
			in->num_ev++;
		}
	}
	closedir(d);
}

static void input_init(input_ctx_t *in, int use_fpga_pad) {
	memset(in, 0, sizeof(*in));
	in->use_fpga_pad = use_fpga_pad;
	in->stdin_is_tty = isatty(STDIN_FILENO);
	if (in->stdin_is_tty && tcgetattr(STDIN_FILENO, &in->orig_term) == 0) {
		struct termios raw = in->orig_term;
		raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
		raw.c_cc[VMIN]  = 0;
		raw.c_cc[VTIME] = 0;
		if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
			in->term_raw = 1;
		}
	}

	if (!in->use_fpga_pad) {
		input_rescan_evdev(in, 1);
	}

	// Drain any stale button/key presses left over from launching via MiSTer Scripts menu
	usleep(120000);
	input_drain(in);
}

static void input_close(input_ctx_t *in) {
	if (in->term_raw) {
		tcsetattr(STDIN_FILENO, TCSANOW, &in->orig_term);
		in->term_raw = 0;
	}
	input_close_evdev(in);
}

static nav_key_t decode_fpga_pad_bits(uint16_t bits) {
	if (bits & ACCEL_PAD_UP)     return NAV_UP;
	if (bits & ACCEL_PAD_DOWN)   return NAV_DOWN;
	if (bits & ACCEL_PAD_LEFT)   return NAV_LEFT;
	if (bits & ACCEL_PAD_RIGHT)  return NAV_RIGHT;
	if (bits & ACCEL_PAD_A)      return NAV_SELECT;
	if (bits & ACCEL_PAD_START)  return NAV_SELECT;
	if (bits & ACCEL_PAD_B)      return NAV_BACK;
	if (bits & ACCEL_PAD_SELECT) return NAV_QUIT;
	return NAV_NONE;
}

static nav_key_t input_poll_raw(input_ctx_t *in, int timeout_ms) {
	struct pollfd pfds[1 + MAX_EVDEV_FDS];
	int nfds = 0;
	int stdin_idx = -1;
	if (in->stdin_is_tty) {
		stdin_idx = nfds++;
		pfds[stdin_idx].fd     = STDIN_FILENO;
		pfds[stdin_idx].events = POLLIN;
	}
	int ev_base = nfds;
	for (int i = 0; i < in->num_ev; i++) {
		pfds[nfds].fd     = in->ev_fds[i];
		pfds[nfds].events = POLLIN;
		nfds++;
	}
	if (nfds == 0) {
		usleep((useconds_t)timeout_ms * 1000U);
		return NAV_NONE;
	}

	int r = poll(pfds, (nfds_t)nfds, timeout_ms);
	if (r <= 0) return NAV_NONE;

	// 1. Keyboard input on tty stdin (SSH / local console)
	if (stdin_idx >= 0 && (pfds[stdin_idx].revents & POLLIN)) {
		unsigned char c = 0;
		if (read(STDIN_FILENO, &c, 1) == 1) {
			if (c == '\r' || c == '\n' || c == ' ') return NAV_SELECT;
			if (c == 'q' || c == 'Q')               return NAV_QUIT;
			if (c == 127 || c == '\b')              return NAV_BACK;
			if (c == 'k' || c == 'w')               return NAV_UP;
			if (c == 'j' || c == 's')               return NAV_DOWN;
			if (c == 'h' || c == 'a')               return NAV_LEFT;
			if (c == 'l' || c == 'd')               return NAV_RIGHT;
			if (c == 27) {
				struct pollfd ep = { STDIN_FILENO, POLLIN, 0 };
				if (poll(&ep, 1, 25) > 0) {
					unsigned char seq[2] = {0, 0};
					if (read(STDIN_FILENO, &seq[0], 1) == 1 && seq[0] == '[' &&
					    read(STDIN_FILENO, &seq[1], 1) == 1) {
						if (seq[1] == 'A') return NAV_UP;
						if (seq[1] == 'B') return NAV_DOWN;
						if (seq[1] == 'C') return NAV_RIGHT;
						if (seq[1] == 'D') return NAV_LEFT;
						if (seq[1] == '5' || seq[1] == '6') {
							unsigned char tilde = 0;
							if (poll(&ep, 1, 25) > 0 && read(STDIN_FILENO, &tilde, 1) == 1 && tilde == '~') {
								return (seq[1] == '5') ? NAV_PGUP : NAV_PGDN;
							}
						}
					}
					return NAV_NONE;
				}
				return NAV_BACK;
			}
		}
	}

	// 2. Gamepad / USB keyboard evdev input (fallback when not using FPGA hps_io pad)
	int quiet_ev = (tui_now_ms() < in->osd_quiet_until_ms);
	int need_rescan = 0;
	for (int i = 0; i < in->num_ev; i++) {
		if (pfds[ev_base + i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			need_rescan = 1;
			continue;
		}
		if (!(pfds[ev_base + i].revents & POLLIN)) continue;
		struct input_event ev;
		ssize_t n;
		while ((n = read(in->ev_fds[i], &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
			if (ev.type == EV_KEY && ev.value == 1) {
				if (ev.code == KEY_F12 || ev.code == BTN_MODE) {
					in->osd_quiet_until_ms = tui_now_ms() + 1200ULL;
					continue;
				}
				if (quiet_ev) continue;
				switch (ev.code) {
					case KEY_UP:
					case BTN_DPAD_UP:    return NAV_UP;
					case KEY_DOWN:
					case BTN_DPAD_DOWN:  return NAV_DOWN;
					case KEY_LEFT:
					case BTN_DPAD_LEFT:  return NAV_LEFT;
					case KEY_RIGHT:
					case BTN_DPAD_RIGHT: return NAV_RIGHT;
					case KEY_PAGEUP:
					case BTN_TL:         return NAV_PGUP;
					case KEY_PAGEDOWN:
					case BTN_TR:         return NAV_PGDN;
					case BTN_SOUTH:      // PlayStation Cross / Xbox A
					case BTN_TRIGGER:
					case KEY_ENTER:
					case KEY_SPACE:      return NAV_SELECT;
					case BTN_EAST:       // PlayStation Circle / Xbox B
					case KEY_ESC:
					case KEY_BACKSPACE:  return NAV_BACK;
					case BTN_START:      return NAV_SELECT;
					case BTN_SELECT:
					case KEY_Q:          return NAV_QUIT;
					default: break;
				}
			} else if (ev.type == EV_ABS) {
				if (ev.code == ABS_HAT0Y) {
					int prev = in->hat_y;
					in->hat_y = ev.value;
					if (!quiet_ev) {
						if (prev == 0 && ev.value < 0) return NAV_UP;
						if (prev == 0 && ev.value > 0) return NAV_DOWN;
					}
				} else if (ev.code == ABS_HAT0X) {
					int prev = in->hat_x;
					in->hat_x = ev.value;
					if (!quiet_ev) {
						if (prev == 0 && ev.value < 0) return NAV_LEFT;
						if (prev == 0 && ev.value > 0) return NAV_RIGHT;
					}
				} else if (ev.code == ABS_Y) {
					int dir = (ev.value < -16000) ? -1 : (ev.value > 16000) ? 1 : 0;
					int prev = in->ana_y;
					in->ana_y = dir;
					if (!quiet_ev && prev == 0 && dir != 0) {
						return (dir < 0) ? NAV_UP : NAV_DOWN;
					}
				} else if (ev.code == ABS_X) {
					int dir = (ev.value < -16000) ? -1 : (ev.value > 16000) ? 1 : 0;
					int prev = in->ana_x;
					in->ana_x = dir;
					if (!quiet_ev && prev == 0 && dir != 0) {
						return (dir < 0) ? NAV_LEFT : NAV_RIGHT;
					}
				}
			}
		}
		if (n < 0 && errno == ENODEV) need_rescan = 1;
	}
	if (need_rescan) {
		input_rescan_evdev(in, 1);
	}
	return NAV_NONE;
}

// Unified wait loop: polls tty stdin + FPGA hps_io gamepad/keyboard + Core OSD + daemon exit!
static nav_key_t tui_wait_event(input_ctx_t *in, chd_app_config_t *cfg,
                                accel_backend_t *accel, int *need_rescan_out,
                                int allow_osd_triggers) {
	int poll_ms = in->use_fpga_pad ? 30 : 120;
	for (;;) {
		if (tui_daemon_should_exit(cfg, accel)) return NAV_DAEMON_EXIT;

		nav_key_t k = input_poll_raw(in, poll_ms);
		if (k != NAV_NONE) return k;

		if (!in->use_fpga_pad) {
			input_rescan_evdev(in, 0);
		}

		if (tui_daemon_should_exit(cfg, accel)) return NAV_DAEMON_EXIT;

		if (accel && accel->fpga_has_video && accel_fpga_alive(accel)) {
			uint32_t osd = 0;
			uint16_t joy_live = 0, joy_edge = 0;
			uint8_t trigs = 0;
			if (accel_read_osd_pad(accel, &osd, &trigs, &joy_live, &joy_edge) == 0) {
				uint64_t now = tui_now_ms();
				uint32_t osd_opts  = osd & OSD_OPTION_MASK;
				uint32_t last_opts = in->last_osd & OSD_OPTION_MASK;
				int osd_changed = 0;

				if (in->osd_push_pending) {
					if (osd_opts == in->osd_pushed_val) {
						// Main_MiSTer reflected our HDMI UI writeback!
						in->last_osd         = osd;
						in->osd_valid        = 1;
						in->osd_push_pending = 0;
					} else if (osd_opts == last_opts && now < in->osd_push_until_ms) {
						// Still waiting for Main_MiSTer to pick up status_set; ignore stale echo
					} else {
						// Either user changed OSD concurrently or writeback timed out
						in->osd_push_pending = 0;
						if (in->osd_valid && osd_opts != last_opts) {
							tui_apply_osd_bits(cfg, osd, in->last_osd, 0, need_rescan_out);
							in->last_osd  = osd;
							in->osd_valid = 1;
							tui_sync_comp_backend(in, cfg, accel, 1);
							osd_changed = 1;
						} else {
							in->last_osd  = osd;
							in->osd_valid = 1;
						}
					}
				} else {
					if (in->osd_valid && osd_opts != last_opts) {
						tui_apply_osd_bits(cfg, osd, in->last_osd, 0, need_rescan_out);
						in->last_osd  = osd;
						in->osd_valid = 1;
						tui_sync_comp_backend(in, cfg, accel, 1);
						osd_changed = 1;
					} else {
						in->last_osd  = osd;
						in->osd_valid = 1;
					}
				}

				if (allow_osd_triggers && (trigs & ACCEL_OSD_TRIG_RIP)) {
					in->osd_quiet_until_ms = now + 900ULL;
					return NAV_OSD_TRIG_RIP;
				}
				if (allow_osd_triggers && (trigs & ACCEL_OSD_TRIG_CONV)) {
					in->osd_quiet_until_ms = now + 900ULL;
					return NAV_OSD_TRIG_CONV;
				}
				if (allow_osd_triggers && (trigs & ACCEL_OSD_TRIG_EXTRACT)) {
					in->osd_quiet_until_ms = now + 900ULL;
					return NAV_OSD_TRIG_EXTRACT;
				}
				if (osd_changed) {
					in->osd_quiet_until_ms = now + 900ULL;
					return NAV_OSD_CHANGED;
				}

				// FPGA v1.3+ hps_io gamepad / analog stick / PS2 keyboard input
				if (in->use_fpga_pad) {
					uint64_t pad_now = tui_now_ms();
					nav_key_t pk = decode_fpga_pad_bits(joy_edge);
					if (pk != NAV_NONE) {
						if (pk == NAV_UP || pk == NAV_DOWN || pk == NAV_LEFT || pk == NAV_RIGHT) {
							in->pad_hold_dir = pk;
							in->pad_repeat_next_ms = pad_now + 400ULL;
						} else {
							in->pad_hold_dir = NAV_NONE;
						}
						return pk;
					}
					// Smooth auto-repeat when holding a D-pad / analog direction
					nav_key_t held_dir = decode_fpga_pad_bits((uint16_t)(joy_live & 0x000FU));
					if (held_dir == NAV_NONE) {
						in->pad_hold_dir = NAV_NONE;
					} else if (held_dir == in->pad_hold_dir && pad_now >= in->pad_repeat_next_ms) {
						in->pad_repeat_next_ms = pad_now + 140ULL;
						return held_dir;
					}
				}
			}
		}
	}
}

static int tui_wait_any_key(input_ctx_t *in, chd_app_config_t *cfg, accel_backend_t *accel) {
	for (;;) {
		nav_key_t k = tui_wait_event(in, cfg, accel, NULL, 0);
		if (k == NAV_DAEMON_EXIT) return -1;
		if (k == NAV_OSD_CHANGED) continue;
		return 0;
	}
}

// ============================================================================
// Folder Browser Sub-Screen
// ============================================================================

static int cmp_dir_name(const void *a, const void *b) {
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int browse_folder_push(char ***entries, int *count, int *cap, const char *name) {
	if (*count >= 8192) return -1;
	if (*count >= *cap) {
		int new_cap = (*cap == 0) ? 128 : (*cap * 2);
		if (new_cap > 8192) new_cap = 8192;
		char **tmp = (char **)realloc(*entries, (size_t)new_cap * sizeof(char *));
		if (!tmp) return -1;
		*entries = tmp;
		*cap = new_cap;
	}
	char *dup = strdup(name);
	if (!dup) return -1;
	(*entries)[(*count)++] = dup;
	return 0;
}

static int browse_folder(input_ctx_t *in, chd_app_config_t *cfg, accel_backend_t *accel,
                         char *cur_dir, size_t cur_dir_sz) {
	int sel = 0;
	int scroll = 0;
	const int max_vis = 14;

	for (;;) {
		char **entries = NULL;
		int count = 0;
		int cap = 0;
		(void)browse_folder_push(&entries, &count, &cap, "[USE THIS FOLDER]");
		if (strcmp(cur_dir, "/") != 0) {
			(void)browse_folder_push(&entries, &count, &cap, "..");
		}

		DIR *d = opendir(cur_dir);
		if (d) {
			struct dirent *ent;
			char full[CUE_PATH_MAX];
			int first_sub = count;
			while ((ent = readdir(d)) != NULL && count < 8192) {
				if (ent->d_name[0] == '.') continue;
				snprintf(full, sizeof(full), "%s/%s",
				         (strcmp(cur_dir, "/") == 0) ? "" : cur_dir, ent->d_name);
				struct stat st;
				if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
					if (browse_folder_push(&entries, &count, &cap, ent->d_name) != 0) break;
				}
			}
			closedir(d);
			if (count - first_sub > 1) {
				qsort(&entries[first_sub], (size_t)(count - first_sub), sizeof(char *), cmp_dir_name);
			}
		}

		if (count <= 0) {
			free(entries);
			return 0;
		}
		if (sel >= count) sel = count - 1;
		if (sel < 0) sel = 0;
		if (sel < scroll) scroll = sel;
		if (sel >= scroll + max_vis) scroll = sel - max_vis + 1;

		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;36m  Select Target Folder  (Up/Dn=Move, L/R=Page, A=Open, B=Done)\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Current: \033[1;33m%.56s\033[0m\n", cur_dir);
		tui_printf("--------------------------------------------------------------------\n");

		for (int i = scroll; i < count && i < scroll + max_vis; i++) {
			if (i == sel) tui_printf("  \033[7m > %-62.62s \033[0m\n", entries[i]);
			else          tui_printf("     %-62.62s\n", entries[i]);
		}
		tui_printf("--------------------------------------------------------------------\n");
		tui_printf("  Showing %d..%d of %d folders  [L/R: Page Up/Dn]\n", scroll + 1,
		           (scroll + max_vis < count) ? scroll + max_vis : count, count);
		tui_flush();

		nav_key_t k = tui_wait_event(in, cfg, accel, NULL, 0);

		int done = 0;
		int aborted = 0;
		if (k == NAV_DAEMON_EXIT) { done = 1; aborted = 1; }
		else if (k == NAV_UP && sel > 0) sel--;
		else if (k == NAV_DOWN && sel + 1 < count) sel++;
		else if (k == NAV_LEFT || k == NAV_PGUP) {
			sel -= max_vis;
			if (sel < 0) sel = 0;
			scroll -= max_vis;
			if (scroll < 0) scroll = 0;
		} else if (k == NAV_RIGHT || k == NAV_PGDN) {
			sel += max_vis;
			if (sel >= count) sel = count - 1;
			scroll += max_vis;
			int max_scroll = (count > max_vis) ? (count - max_vis) : 0;
			if (scroll > max_scroll) scroll = max_scroll;
		} else if (k == NAV_BACK || k == NAV_QUIT) done = 1;
		else if (k == NAV_SELECT) {
			if (sel == 0) {
				done = 1;
			} else if (strcmp(entries[sel], "..") == 0) {
				char *sl = strrchr(cur_dir, '/');
				if (sl == cur_dir) cur_dir[1] = '\0';
				else if (sl)       *sl = '\0';
				sel = 0; scroll = 0;
			} else {
				char next[CUE_PATH_MAX];
				snprintf(next, sizeof(next), "%s/%s",
				         (strcmp(cur_dir, "/") == 0) ? "" : cur_dir, entries[sel]);
				snprintf(cur_dir, cur_dir_sz, "%s", next);
				sel = 0; scroll = 0;
			}
		}

		for (int i = 0; i < count; i++) free(entries[i]);
		free(entries);
		if (done) return aborted ? -1 : 0;
	}
}

// ============================================================================
// Live Conversion / Ripping Screen + Bottleneck Visualizer
// ============================================================================

typedef struct {
	size_t                  disc_idx;
	size_t                  disc_total;
	const char             *disc_name;
	const char             *fpga_banner;
	const char             *mode_label;
	input_ctx_t            *in;
	const chd_app_config_t *cfg;
	accel_backend_t        *accel;
	uint64_t                last_poll_ms;
	uint64_t                cancel_confirm_until_ms;
	int                     cancel_confirm_sec;
	int                     cancelling;
	int                     daemon_exit;
	int                     has_last;
	char                    last_phase[24];
	uint32_t                last_done;
	uint32_t                last_total;
	chd_telemetry_t         last_telem;
} tui_prog_ctx_t;

static void tui_progress_drain_inputs(input_ctx_t *in, accel_backend_t *accel) {
	if (in) input_drain(in);
	if (accel && accel->fpga_has_video && accel_fpga_alive(accel)) {
		uint32_t osd = 0;
		uint16_t jlive = 0, jedge = 0;
		uint8_t trigs = 0;
		(void)accel_read_osd_pad(accel, &osd, &trigs, &jlive, &jedge);
	}
}

static void tui_progress_cb(const char *phase, uint32_t done, uint32_t total,
                            const chd_telemetry_t *t, void *userdata) {
	tui_prog_ctx_t *p = (tui_prog_ctx_t *)userdata;
	if (phase && phase != p->last_phase) {
		snprintf(p->last_phase, sizeof(p->last_phase), "%s", phase);
	}
	p->last_done  = done;
	p->last_total = total;
	if (t && t != &p->last_telem) {
		p->last_telem = *t;
	}
	p->has_last = 1;

	double pct = (total > 0) ? (100.0 * (double)done / (double)total) : 0.0;

	uint64_t conv_ns = t->disk_read_ns + t->prep_ecc_ns + t->sha1_arm_ns +
	                   t->zstd_arm_ns + t->flac_arm_ns + t->fpga_wait_ns +
	                   t->disk_write_ns;
	if (conv_ns == 0) conv_ns = 1;

	double dom_pct = 0.0;
	const char *dom = telemetry_bottleneck_label(t, &dom_pct);

	double rd_p   = 100.0 * (double)t->disk_read_ns  / (double)conv_ns;
	double wr_p   = 100.0 * (double)t->disk_write_ns / (double)conv_ns;
	double zs_p   = 100.0 * (double)t->zstd_arm_ns   / (double)conv_ns;
	double fl_p   = 100.0 * (double)t->flac_arm_ns   / (double)conv_ns;
	double sh_p   = 100.0 * (double)t->sha1_arm_ns   / (double)conv_ns;
	double ec_p   = 100.0 * (double)t->prep_ecc_ns   / (double)conv_ns;
	double fp_p   = 100.0 * (double)t->fpga_wait_ns  / (double)conv_ns;
	uint64_t ddr_ns = t->fpga_ddr_wr_ns + t->fpga_ddr_rd_ns;
	double fd_p   = 100.0 * (double)ddr_ns           / (double)conv_ns;
	double fz_p   = 100.0 * (double)t->fpga_zstd_ns  / (double)conv_ns;
	double fs_p   = 100.0 * (double)t->fpga_sha1_ns  / (double)conv_ns;
	double ff_p   = 100.0 * (double)t->fpga_flac_ns  / (double)conv_ns;

	int is_verify = (phase && strcmp(phase, "VERIFYING") == 0);
	uint64_t elapsed_ns = is_verify ? t->verify_ns : conv_ns;
	double done_mb = (double)done * ((double)t->raw_bytes_in / (double)(total ? total : 1)) / (1024.0 * 1024.0);
	double speed   = (elapsed_ns > 1000000ULL) ? (done_mb / ((double)elapsed_ns / 1e9)) : 0.0;

	tui_clear();
	tui_printf("\033[1;36m====================================================================\033[0m\n");
	tui_printf("\033[1;36m  %s — %s\033[0m\n", p->mode_label, p->fpga_banner);
	tui_printf("\033[1;36m====================================================================\033[0m\n");
	tui_printf("  Disc [%zu / %zu]: \033[1;37m%.50s\033[0m\n", p->disc_idx + 1, p->disc_total, p->disc_name);
	tui_printf("  Phase       : \033[1;32m%-12s\033[0m  Speed: \033[1;33m%5.2f MiB/s\033[0m\n", phase, speed);
	tui_printf("  Progress    : ");
	tui_draw_bar(pct, 36);
	tui_printf(" %5.1f%% (%u/%u)\n", pct, done, total);
	tui_printf("--------------------------------------------------------------------\n");
	tui_printf("  \033[1;33mLIVE BOTTLENECK: %-12s (%4.1f%% of conversion time)\033[0m\n", dom, dom_pct);
	tui_printf("--------------------------------------------------------------------\n");
	tui_printf("  Disk Read   : "); tui_draw_bar(rd_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", rd_p, (double)t->disk_read_ns / 1e9);
	tui_printf("  Disk Write  : "); tui_draw_bar(wr_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", wr_p, (double)t->disk_write_ns / 1e9);
	tui_printf("  ARM Zstd    : "); tui_draw_bar(zs_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", zs_p, (double)t->zstd_arm_ns / 1e9);
	tui_printf("  ARM FLAC    : "); tui_draw_bar(fl_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", fl_p, (double)t->flac_arm_ns / 1e9);
	tui_printf("  ARM SHA-1   : "); tui_draw_bar(sh_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", sh_p, (double)t->sha1_arm_ns / 1e9);
	tui_printf("  ARM ECC     : "); tui_draw_bar(ec_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", ec_p, (double)t->prep_ecc_ns / 1e9);
	tui_printf("  FPGA Wait   : "); tui_draw_bar(fp_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", fp_p, (double)t->fpga_wait_ns / 1e9);
	if (t->fpga_wait_ns > 0) {
		tui_printf("   - DDR Copy : "); tui_draw_bar(fd_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", fd_p, (double)ddr_ns / 1e9);
		tui_printf("   - HW Zstd  : "); tui_draw_bar(fz_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", fz_p, (double)t->fpga_zstd_ns / 1e9);
		tui_printf("   - HW SHA-1 : "); tui_draw_bar(fs_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", fs_p, (double)t->fpga_sha1_ns / 1e9);
		tui_printf("   - HW FLAC  : "); tui_draw_bar(ff_p, 26); tui_printf(" %5.1f%% (%5.1fs)\n", ff_p, (double)t->fpga_flac_ns / 1e9);
	}
	tui_printf("====================================================================\n");
	if (p->cancelling) {
		tui_printf("\033[1;31m  [!] CANCELLING JOB & CLEANING UP TEMPORARY FILES...\033[0m\n");
	} else if (p->cancel_confirm_until_ms != 0) {
		uint64_t now = tui_now_ms();
		int rem_s = (p->cancel_confirm_until_ms > now)
		          ? (int)((p->cancel_confirm_until_ms - now + 999ULL) / 1000ULL) : 1;
		tui_printf("\033[1;33m  [!] Press B / Esc / Q again to CANCEL & delete .tmp (%ds)...\033[0m\n", rem_s);
	} else {
		tui_printf("  Cancel: Press B / Esc / Q  (or Core OSD -> Cancel Running Job)\n");
	}
	tui_flush();
}

static void tui_progress_redraw(tui_prog_ctx_t *p) {
	if (!p || !p->has_last) return;
	tui_progress_cb(p->last_phase, p->last_done, p->last_total, &p->last_telem, p);
}

static int tui_cancel_cb(void *userdata) {
	tui_prog_ctx_t *p = (tui_prog_ctx_t *)userdata;
	if (!p) return 0;
	if (p->cancelling) return 1;

	if (s_got_signal) {
		p->cancelling  = 1;
		p->daemon_exit = 1;
		tui_progress_redraw(p);
		return 1;
	}

	uint64_t now = tui_now_ms();
	if (now - p->last_poll_ms < 80ULL) return 0;
	p->last_poll_ms = now;

	if (p->cfg && tui_daemon_should_exit(p->cfg, p->accel)) {
		p->cancelling  = 1;
		p->daemon_exit = 1;
		tui_progress_redraw(p);
		return 1;
	}

	int want_btn_cancel = 0;
	int want_osd_cancel = 0;

	if (p->in) {
		nav_key_t k = input_poll_raw(p->in, 0);
		if (k == NAV_BACK || k == NAV_QUIT) {
			want_btn_cancel = 1;
		}
	}

	if (p->accel && p->accel->fpga_has_video && accel_fpga_alive(p->accel)) {
		uint32_t osd = 0;
		uint16_t jlive = 0, jedge = 0;
		uint8_t trigs = 0;
		if (accel_read_osd_pad(p->accel, &osd, &trigs, &jlive, &jedge) == 0) {
			if (trigs & ACCEL_OSD_TRIG_CANCEL) {
				want_osd_cancel = 1;
			}
			if (p->in && p->in->use_fpga_pad) {
				nav_key_t pk = decode_fpga_pad_bits(jedge);
				if (pk == NAV_BACK || pk == NAV_QUIT) {
					want_btn_cancel = 1;
				}
			}
		}
	}

	// Core OSD "Cancel Running Job" is already an intentional 2-step menu action -> cancel immediately!
	if (want_osd_cancel) {
		p->cancelling = 1;
		tui_progress_redraw(p);
		return 1;
	}

	// On-screen B / Esc / Q uses a non-blocking 2-press confirmation (4s window) so an
	// accidental controller bump never aborts a long rip/conversion!
	if (want_btn_cancel) {
		if (p->cancel_confirm_until_ms != 0 && now <= p->cancel_confirm_until_ms) {
			p->cancelling = 1;
			tui_progress_redraw(p);
			return 1;
		}
		p->cancel_confirm_until_ms = now + 4000ULL;
		p->cancel_confirm_sec      = 4;
		tui_progress_redraw(p);
		return 0;
	}

	if (p->cancel_confirm_until_ms != 0) {
		if (now >= p->cancel_confirm_until_ms) {
			p->cancel_confirm_until_ms = 0;
			p->cancel_confirm_sec      = 0;
			tui_progress_redraw(p);
		} else {
			int rem_s = (int)((p->cancel_confirm_until_ms - now + 999ULL) / 1000ULL);
			if (rem_s != p->cancel_confirm_sec) {
				p->cancel_confirm_sec = rem_s;
				tui_progress_redraw(p);
			}
		}
	}

	return 0;
}

// ============================================================================
// Rip Destination Picker & Cycling Helpers (MiSTer Priority / Drive / Explicit)
// ============================================================================

static void format_rip_dest_summary(const chd_app_config_t *cfg, char *out, size_t out_sz) {
	if (cfg->rip_dest_mode == RIP_DEST_MISTER_AUTO) {
		snprintf(out, out_sz, "Auto (MiSTer Priority)");
	} else if (cfg->rip_dest_mode == RIP_DEST_DRIVE) {
		snprintf(out, out_sz, "Drive: %.26s (+Sys)", cfg->rip_drive_root);
	} else {
		const char *p = cfg->rip_dest[0] ? cfg->rip_dest : cfg->target_dir;
		snprintf(out, out_sz, "Explicit: %.32s", p);
	}
}

static void cycle_rip_dest(chd_app_config_t *cfg, int step) {
	rip_drive_info_t drives[RIP_MAX_DRIVES];
	int nd = disc_enumerate_mister_drives(drives, RIP_MAX_DRIVES);
	int total = nd + 2;
	int cur = 0;
	if (cfg->rip_dest_mode == RIP_DEST_DRIVE) {
		cur = 1;
		for (int i = 0; i < nd; i++) {
			if (strcmp(cfg->rip_drive_root, drives[i].root_path) == 0) {
				cur = 1 + i;
				break;
			}
		}
	} else if (cfg->rip_dest_mode == RIP_DEST_EXPLICIT) {
		cur = nd + 1;
	}

	int nxt = (cur + step + total) % total;
	if (nxt == 0) {
		cfg->rip_dest_mode = RIP_DEST_MISTER_AUTO;
	} else if (nxt <= nd) {
		cfg->rip_dest_mode = RIP_DEST_DRIVE;
		snprintf(cfg->rip_drive_root, sizeof(cfg->rip_drive_root), "%s", drives[nxt - 1].root_path);
	} else {
		cfg->rip_dest_mode = RIP_DEST_EXPLICIT;
		if (!cfg->rip_dest[0]) {
			snprintf(cfg->rip_dest, sizeof(cfg->rip_dest), "%s", cfg->target_dir);
		}
	}
}

static int choose_rip_dest(input_ctx_t *in, chd_app_config_t *cfg, accel_backend_t *accel) {
	rip_drive_info_t drives[RIP_MAX_DRIVES];
	int nd = disc_enumerate_mister_drives(drives, RIP_MAX_DRIVES);
	int total = nd + 2;

	int sel = 0;
	if (cfg->rip_dest_mode == RIP_DEST_DRIVE) {
		for (int i = 0; i < nd; i++) {
			if (strcmp(cfg->rip_drive_root, drives[i].root_path) == 0) {
				sel = 1 + i;
				break;
			}
		}
	} else if (cfg->rip_dest_mode == RIP_DEST_EXPLICIT) {
		sel = nd + 1;
	}

	for (;;) {
		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;36m  Select SuperDock Rip Destination  (A/Enter=Choose, B/Esc=Back)\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  MiSTer priority order: usb0..5 -> network -> fat/cifs -> fat\n");
		tui_printf("--------------------------------------------------------------------\n");

		for (int i = 0; i < total; i++) {
			char line[96];
			if (i == 0) {
				snprintf(line, sizeof(line), "Auto (MiSTer Priority + Auto-System Folder)");
			} else if (i <= nd) {
				snprintf(line, sizeof(line), "Drive + Auto-System : %.40s", drives[i - 1].label);
			} else {
				const char *curp = cfg->rip_dest[0] ? cfg->rip_dest : cfg->target_dir;
				snprintf(line, sizeof(line), "Explicit Folder...  : %.40s", curp);
			}
			if (i == sel) tui_printf("  \033[7m > %-62.62s \033[0m\n", line);
			else          tui_printf("     %-62.62s\n", line);
		}
		tui_printf("--------------------------------------------------------------------\n");
		tui_flush();

		nav_key_t k = tui_wait_event(in, cfg, accel, NULL, 0);
		if (k == NAV_DAEMON_EXIT) return -1;
		if (k == NAV_OSD_CHANGED) continue;

		if (k == NAV_UP)        sel = (sel + total - 1) % total;
		else if (k == NAV_DOWN) sel = (sel + 1) % total;
		else if (k == NAV_BACK || k == NAV_QUIT) return 0;
		else if (k == NAV_SELECT) {
			if (sel == 0) {
				cfg->rip_dest_mode = RIP_DEST_MISTER_AUTO;
				return 0;
			} else if (sel <= nd) {
				cfg->rip_dest_mode = RIP_DEST_DRIVE;
				snprintf(cfg->rip_drive_root, sizeof(cfg->rip_drive_root), "%s", drives[sel - 1].root_path);
				return 0;
			} else {
				if (!cfg->rip_dest[0]) {
					snprintf(cfg->rip_dest, sizeof(cfg->rip_dest), "%s", cfg->target_dir);
				}
				if (browse_folder(in, cfg, accel, cfg->rip_dest, sizeof(cfg->rip_dest)) != 0) {
					return -1;
				}
				cfg->rip_dest_mode = RIP_DEST_EXPLICIT;
				return 0;
			}
		}
	}
}

// ============================================================================
// Dynamic Engine Banner & Labels (updates live on FPGA <-> ARM SW toggle)
// ============================================================================

static void tui_format_banner(const accel_backend_t *accel, char *out, size_t out_sz) {
	if (accel && accel->hybrid_mode && (accel->fpga_has_sha1 || accel->fpga_has_flac)) {
		snprintf(out, out_sz, "Hybrid v%u.%u (FPGA+ARM L%d)",
		         accel->fpga_ver_maj, accel->fpga_ver_min, accel->zstd_level);
	} else if (accel && (accel->fpga_has_zstd || accel->fpga_has_sha1 || accel->fpga_has_flac)) {
		snprintf(out, out_sz, "FPGA v%u.%u (%s%s%s%s)",
		         accel->fpga_ver_maj, accel->fpga_ver_min,
		         accel->fpga_has_zstd ? (accel->fpga_has_sdram_chains ? "SDRAM-Zstd" : "Zstd") : "",
		         accel->fpga_has_flac ? "+FLAC" : "",
		         accel->fpga_has_sha1 ? "+SHA1" : "",
		         (accel->fpga_ver_min >= 9 && accel->fpga_has_flac) ? " LPC12" : "");
	} else if (accel && accel->fpga_detected) {
		snprintf(out, out_sz, "ARM Software (FPGA Idle)");
	} else {
		snprintf(out, out_sz, "ARM Software Engine");
	}
}

static const char *tui_engine_value_str(const chd_app_config_t *cfg, const accel_backend_t *accel) {
	if (!accel || !accel->fpga_detected) {
		return "ARM Software (no FPGA core)";
	}
	if (cfg->force_sw) {
		return "ARM Software (CPU only)";
	}
	if (accel->hybrid_mode) {
		return "Hybrid (FPGA SHA1/FLAC + ARM)";
	}
	if (accel->fpga_has_sdram_chains) {
		return "FPGA SDRAM (64K Chains+LPC12)";
	}
	if (accel->fpga_has_flac) {
		return (accel->fpga_ver_min >= 9) ? "FPGA Accel (Zstd+LPC12+SHA1)" : "FPGA Accel (Zstd+FLAC+SHA1)";
	}
	return "FPGA Accel (Zstd+SHA1)";
}

static const char *tui_audio_codec_str(const chd_app_config_t *cfg, const accel_backend_t *accel) {
	if (cfg->opts.audio_codec == AUDIO_CODEC_FLAC) {
		if (accel && accel->fpga_has_flac) {
			return (accel->fpga_ver_min >= 9) ? "FLAC (cdfl, FPGA LPC-12)" : "FLAC (cdfl, FPGA HW)";
		}
		return "FLAC (cdfl, ARM SW)";
	}
	if (accel && accel->fpga_has_zstd) return "Zstd (cdzs, FPGA HW)";
	return "Zstd (cdzs, ARM SW)";
}

static const char *tui_comp_mode_str(const chd_app_config_t *cfg, const accel_backend_t *accel) {
	(void)accel;
	return chd_comp_mode_name(cfg->opts.comp_mode);
}

static const char *tui_extract_engine_str(const chd_app_config_t *cfg, const accel_backend_t *accel) {
	if (!accel || !accel->fpga_detected) return "ARM Dual-Core NEON (SW)";
	if (cfg->force_sw) return "ARM Dual-Core NEON (SW)";
	if (accel->fpga_has_sha1) return "FPGA HW SHA1+CRC16 + NEON";
	return "ARM Dual-Core NEON (SW)";
}

// ============================================================================
// Shared Action Executors (Optical Rip & Batch Conversion)
// ============================================================================

static int run_rip_now(input_ctx_t *in, chd_app_config_t *cfg,
                       accel_backend_t *accel) {
	char fpga_banner[64];
	tui_format_banner(accel, fpga_banner, sizeof(fpga_banner));

	tui_clear();
	tui_printf("\033[1;36m====================================================================\033[0m\n");
	tui_printf("\033[1;36m  SuperDock Optical Disc Ripper — Scanning %s...\033[0m\n", cfg->rip_device);
	tui_printf("\033[1;36m====================================================================\033[0m\n");
	tui_printf("  Reading TOC, identifying console, and checking Redump database...\n");
	tui_flush();

	cd_drive_t drv;
	char err[256] = {0};
	if (cd_drive_open(&drv, cfg->rip_device, err, sizeof(err)) != 0) {
		tui_printf("\n  \033[1;31mERROR: %s\033[0m\n", err);
		tui_printf("\n  Insert a CD-ROM into the SuperDock and try again.\n");
		tui_printf("  Press any button / key to return...\n");
		tui_flush();
		return tui_wait_any_key(in, cfg, accel);
	}

	disc_identity_t id;
	disc_identify(&drv, &id);
	disc_resolve_title(&id, cfg->lookup_script, !cfg->rip_offline);

	char out_dir[CUE_PATH_MAX];
	char mode_desc[192];
	cue_disc_t disc;
	disc_resolve_rip_dir(&id, cfg->rip_dest_mode, cfg->rip_drive_root, cfg->rip_dest,
	                     out_dir, sizeof(out_dir), mode_desc, sizeof(mode_desc));
	cd_drive_to_cue_disc(&drv, out_dir, id.resolved_title, &disc);

	chd_telemetry_t dt;
	tui_prog_ctx_t pctx;
	memset(&pctx, 0, sizeof(pctx));
	pctx.disc_idx    = 0;
	pctx.disc_total  = 1;
	pctx.disc_name   = id.resolved_title;
	pctx.fpga_banner = fpga_banner;
	pctx.mode_label  = "SuperDock Optical Ripper";
	pctx.in          = in;
	pctx.cfg         = cfg;
	pctx.accel       = accel;

	chd_convert_opts_t opts_run = cfg->opts;
	opts_run.cancel_cb       = tui_cancel_cb;
	opts_run.cancel_userdata = &pctx;

	tui_progress_drain_inputs(in, accel);
	char out_chd[CUE_PATH_MAX];
	chd_convert_result_t r = chd_rip_disc(
		&drv, &disc, &opts_run, accel, &dt,
		tui_progress_cb, &pctx,
		out_chd, sizeof(out_chd), err, sizeof(err));
	uint32_t rec = drv.recovered_sectors;
	uint32_t gap = drv.blanked_gap_sectors;
	cd_drive_close(&drv);

	if (r == CONVERT_CANCELLED && pctx.daemon_exit) {
		return -1;
	}

	int eject_rc = -2; // -2 = not requested, 0 = ok, -1 = failed
	if (r == CONVERT_OK && cfg->rip_eject) {
		eject_rc = cd_drive_eject(cfg->rip_device);
	}

	tui_clear();
	tui_printf("\033[1;36m====================================================================\033[0m\n");
	if (r == CONVERT_OK) {
		const char *sl = strrchr(out_chd, '/');
		const char *fname = sl ? (sl + 1) : out_chd;
		char dir_disp[64];
		if (sl && sl > out_chd) {
			size_t dlen = (size_t)(sl - out_chd);
			if (dlen <= 58) {
				snprintf(dir_disp, sizeof(dir_disp), "%.*s", (int)dlen, out_chd);
			} else {
				snprintf(dir_disp, sizeof(dir_disp), "%.26s...%.*s", out_chd, 29, sl - 29);
			}
		} else {
			snprintf(dir_disp, sizeof(dir_disp), ".");
		}
		tui_printf("\033[1;32m  SuperDock Rip Complete & Verified!\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Dir   : %s\n", dir_disp);
		tui_printf("  File  : %.58s\n", fname);
		tui_printf("  Opts  : cdzs%s | %u frames/hunk%s\n",
		           cfg->opts.audio_codec == AUDIO_CODEC_FLAC ? "+cdfl" : " (all)",
		           cfg->opts.frames_per_hunk,
		           eject_rc == 0 ? " | Tray ejected" :
		           eject_rc == -1 ? " | Eject failed!" : "");
		if (rec > 0 || gap > 0) {
			tui_printf("  Notes : %u retried sector(s), %u boundary gap sector(s) blanked\n", rec, gap);
		}
		tui_print_report(id.resolved_title, &dt);
	} else if (r == CONVERT_CANCELLED) {
		tui_printf("\033[1;33m  SuperDock Rip Cancelled\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Disc  : %.58s\n", id.resolved_title);
		tui_printf("  Clean : Temporary files (.chd.tmp) removed.\n");
		usleep(120000);
		tui_progress_drain_inputs(in, accel);
	} else if (r == CONVERT_SKIPPED_EXISTS) {
		tui_printf("\033[1;33m  Skipped — CHD Already Exists\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Existing: %.56s\n", out_chd);
	} else {
		tui_printf("\033[1;31m  SuperDock Rip Failed\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Error: %.60s\n", err);
	}
	tui_printf("\n  Press A / Enter / B / Q to return...\n");
	tui_flush();
	return tui_wait_any_key(in, cfg, accel);
}

static int run_convert_batch_now(input_ctx_t *in, chd_app_config_t *cfg,
                                 accel_backend_t *accel) {
	char fpga_banner[64];
	tui_format_banner(accel, fpga_banner, sizeof(fpga_banner));

	cue_list_t scan;
	memset(&scan, 0, sizeof(scan));
	cue_scan_dir(cfg->target_dir, cfg->recursive, &scan);

	if (scan.count == 0) {
		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;33m  Batch Converter — No .cue or .iso Discs Found\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Folder    : %.54s\n", cfg->target_dir);
		tui_printf("  Recursive : %s\n", cfg->recursive ? "ON" : "OFF");
		tui_printf("\n  Change Target Folder or toggle Recursive, then try again.\n");
		tui_printf("  Press any button / key to return...\n");
		tui_flush();
		cue_list_free(&scan);
		return tui_wait_any_key(in, cfg, accel);
	}

	chd_telemetry_t batch_t;
	telemetry_reset(&batch_t);
	size_t ok_cnt = 0, clean_cnt = 0, skip_cnt = 0, fail_cnt = 0;
	char last_err[256] = {0};
	int cancelled = 0;
	char cancelled_disc[256] = {0};

	tui_progress_drain_inputs(in, accel);

	for (size_t i = 0; i < scan.count; i++) {
		if (tui_daemon_should_exit(cfg, accel)) {
			cue_list_free(&scan);
			return -1;
		}
		cue_disc_t disc;
		char err[256] = {0};
		if (cue_parse(scan.paths[i], &disc, err, sizeof(err)) != 0) {
			fail_cnt++;
			snprintf(last_err, sizeof(last_err), "%s", err);
			continue;
		}
		chd_telemetry_t dt;
		tui_prog_ctx_t pctx;
		memset(&pctx, 0, sizeof(pctx));
		pctx.disc_idx    = i;
		pctx.disc_total  = scan.count;
		pctx.disc_name   = disc.disc_name;
		pctx.fpga_banner = fpga_banner;
		pctx.mode_label  = "MiSTer CHD Batch Converter";
		pctx.in          = in;
		pctx.cfg         = cfg;
		pctx.accel       = accel;

		chd_convert_opts_t opts_run = cfg->opts;
		opts_run.cancel_cb       = tui_cancel_cb;
		opts_run.cancel_userdata = &pctx;

		char out_chd[CUE_PATH_MAX];
		chd_convert_result_t r = chd_convert_disc(
			&disc, &opts_run, accel, &dt,
			tui_progress_cb, &pctx,
			out_chd, sizeof(out_chd), err, sizeof(err));
		if (r == CONVERT_CANCELLED) {
			if (pctx.daemon_exit) {
				cue_list_free(&scan);
				return -1;
			}
			cancelled = 1;
			snprintf(cancelled_disc, sizeof(cancelled_disc), "%s", disc.disc_name);
			break;
		} else if (r == CONVERT_OK) {
			ok_cnt++;
			telemetry_add(&batch_t, &dt);
		} else if (r == CONVERT_SKIPPED_DELETED) {
			clean_cnt++;
		} else if (r == CONVERT_SKIPPED_EXISTS) {
			skip_cnt++;
		} else {
			fail_cnt++;
			snprintf(last_err, sizeof(last_err), "%.64s: %.188s", disc.disc_name, err);
		}
	}
	batch_t.end_ns = telemetry_now_ns();
	cue_list_free(&scan);

	tui_clear();
	tui_printf("\033[1;36m====================================================================\033[0m\n");
	if (cancelled) {
		tui_printf("\033[1;33m  Batch Cancelled!  Conv: %zu  Clean: %zu  Skip: %zu  Fail: %zu\033[0m\n",
		           ok_cnt, clean_cnt, skip_cnt, fail_cnt);
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Stopped : %.56s\n", cancelled_disc);
		tui_printf("  Clean   : Incomplete temporary files (.chd.tmp) removed.\n");
		usleep(120000);
		tui_progress_drain_inputs(in, accel);
	} else {
		if (clean_cnt > 0) {
			tui_printf("\033[1;32m  Batch Complete!  Conv: %zu  Clean: %zu  Skip: %zu  Fail: %zu\033[0m\n",
			           ok_cnt, clean_cnt, skip_cnt, fail_cnt);
		} else {
			tui_printf("\033[1;32m  Batch Complete!  Converted: %zu  Skipped: %zu  Failed: %zu\033[0m\n",
			           ok_cnt, skip_cnt, fail_cnt);
		}
		tui_printf("\033[1;36m====================================================================\033[0m\n");
	}
	if (ok_cnt > 0) {
		tui_print_report("Batch Total", &batch_t);
	}
	if (fail_cnt > 0) {
		tui_printf("  \033[1;31mLast Error: %.56s\033[0m\n", last_err);
	}
	tui_printf("\n  Press A / Enter / B / Q to return...\n");
	tui_flush();
	return tui_wait_any_key(in, cfg, accel);
}

static int run_extract_batch_now(input_ctx_t *in, chd_app_config_t *cfg,
                                 accel_backend_t *accel) {
	char fpga_banner[64];
	tui_format_banner(accel, fpga_banner, sizeof(fpga_banner));

	cue_list_t scan;
	memset(&scan, 0, sizeof(scan));
	chd_scan_dir(cfg->extract_dir, cfg->extract_recursive, &scan);

	if (scan.count == 0) {
		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;33m  CHD Extractor — No .chd Files Found\033[0m\n");
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Folder    : %.54s\n", cfg->extract_dir);
		tui_printf("  Recursive : %s\n", cfg->extract_recursive ? "ON" : "OFF");
		tui_printf("\n  Change Source Folder or toggle Recursive, then try again.\n");
		tui_printf("  Press any button / key to return...\n");
		tui_flush();
		cue_list_free(&scan);
		return tui_wait_any_key(in, cfg, accel);
	}

	chd_telemetry_t batch_t;
	telemetry_reset(&batch_t);
	size_t ok_cnt = 0, skip_cnt = 0, fail_cnt = 0;
	char last_err[256] = {0};
	int cancelled = 0;
	char cancelled_disc[256] = {0};

	tui_progress_drain_inputs(in, accel);

	for (size_t i = 0; i < scan.count; i++) {
		if (tui_daemon_should_exit(cfg, accel)) {
			cue_list_free(&scan);
			return -1;
		}
		const char *sl = strrchr(scan.paths[i], '/');
		const char *dname = sl ? (sl + 1) : scan.paths[i];

		chd_telemetry_t dt;
		tui_prog_ctx_t pctx;
		memset(&pctx, 0, sizeof(pctx));
		pctx.disc_idx    = i;
		pctx.disc_total  = scan.count;
		pctx.disc_name   = dname;
		pctx.fpga_banner = fpga_banner;
		pctx.mode_label  = "MiSTer CHD Extractor";
		pctx.in          = in;
		pctx.cfg         = cfg;
		pctx.accel       = accel;

		chd_extract_opts_t opts_run = cfg->extract_opts;
		opts_run.cancel_cb       = tui_cancel_cb;
		opts_run.cancel_userdata = &pctx;

		char out_primary[CUE_PATH_MAX] = {0};
		char err[256] = {0};
		chd_extract_fmt_t act_fmt = opts_run.format;
		chd_extract_result_t r = chd_extract_disc(
			scan.paths[i], &opts_run, accel, &dt,
			tui_progress_cb, &pctx,
			out_primary, sizeof(out_primary), &act_fmt,
			err, sizeof(err));
		if (r == EXTRACT_CANCELLED) {
			if (pctx.daemon_exit) {
				cue_list_free(&scan);
				return -1;
			}
			cancelled = 1;
			snprintf(cancelled_disc, sizeof(cancelled_disc), "%s", dname);
			break;
		} else if (r == EXTRACT_OK) {
			ok_cnt++;
			telemetry_add(&batch_t, &dt);
		} else if (r == EXTRACT_SKIPPED_EXISTS) {
			skip_cnt++;
		} else {
			fail_cnt++;
			snprintf(last_err, sizeof(last_err), "%.64s: %.188s", dname, err);
		}
	}
	batch_t.end_ns = telemetry_now_ns();
	cue_list_free(&scan);

	tui_clear();
	tui_printf("\033[1;36m====================================================================\033[0m\n");
	if (cancelled) {
		tui_printf("\033[1;33m  Extract Cancelled!  Done: %zu  Skip: %zu  Fail: %zu\033[0m\n",
		           ok_cnt, skip_cnt, fail_cnt);
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Stopped : %.56s\n", cancelled_disc);
		tui_printf("  Clean   : Partial temp files removed; source .chd preserved.\n");
		usleep(120000);
		tui_progress_drain_inputs(in, accel);
	} else {
		tui_printf("\033[1;32m  Extract Complete!  Extracted: %zu  Skipped: %zu  Failed: %zu\033[0m\n",
		           ok_cnt, skip_cnt, fail_cnt);
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Format  : %s%s\n", chd_extract_fmt_name(cfg->extract_opts.format),
		           cfg->extract_opts.delete_chd ? " | Verified .chd deleted" : "");
	}
	if (ok_cnt > 0) {
		tui_print_report("Extract Total", &batch_t);
	}
	if (fail_cnt > 0) {
		tui_printf("  \033[1;31mLast Error: %.56s\033[0m\n", last_err);
	}
	tui_printf("\n  Press A / Enter / B / Q to return...\n");
	tui_flush();
	return tui_wait_any_key(in, cfg, accel);
}

// ============================================================================
// Page 1: Neutral Home Page (for `_Utility -> chd_accel` & `--ui-home`)
// ============================================================================

static int run_page_home(input_ctx_t *in, chd_app_config_t *cfg,
                         accel_backend_t *accel, tui_page_t *page_io) {
	int sel = 0;
	int num_items = cfg->core_daemon ? 3 : 4;

	for (;;) {
		char fpga_banner[64];
		tui_format_banner(accel, fpga_banner, sizeof(fpga_banner));
		char rip_dest_sum[64];
		format_rip_dest_summary(cfg, rip_dest_sum, sizeof(rip_dest_sum));

		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;36m  MiSTer FPGA CHD Utility — %s\033[0m\n", fpga_banner);
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Choose a mode below, or use MiSTer Core OSD (P1/P2/P3):\n");
		tui_printf("--------------------------------------------------------------------\n");

		char labels[4][96];
		snprintf(labels[0], sizeof(labels[0]), "[1] SuperDock Optical Disc Ripper   (%.18s -> .chd)", cfg->rip_device);
		snprintf(labels[1], sizeof(labels[1]), "[2] CUE / BIN / ISO Batch Converter (folder -> .chd)");
		snprintf(labels[2], sizeof(labels[2]), "[3] CHD Extractor / Decompressor    (.chd -> .cue/.bin/.iso)");
		snprintf(labels[3], sizeof(labels[3]), "[4] Quit");

		for (int i = 0; i < num_items; i++) {
			const char *color = (i == 0) ? "\033[1;36m" : (i == 1) ? "\033[1;32m" : (i == 2) ? "\033[1;35m" : "";
			if (i == sel) tui_printf("  \033[7m > %-62.62s \033[0m\n", labels[i]);
			else          tui_printf("   %s  %-62.62s\033[0m\n", color, labels[i]);
		}

		tui_printf("--------------------------------------------------------------------\n");
		tui_printf("  \033[1;33mACTIVE SETTINGS\033[0m  (Live-synced with MiSTer Core OSD P1/P2/P3)\n");
		tui_printf("--------------------------------------------------------------------\n");
		tui_printf("  Engine      : %s%-26.26s\033[0m  Comp: %s (L%d)\n",
		           cfg->force_sw ? "\033[1;33m" : "\033[1;32m",
		           tui_engine_value_str(cfg, accel),
		           chd_comp_mode_short(cfg->opts.comp_mode),
		           cfg->opts.zstd_level);
		tui_printf("  Rip Dest    : %-28.28s  Eject: %-3s  Lookup: %s\n",
		           rip_dest_sum,
		           cfg->rip_eject ? "ON" : "OFF",
		           cfg->rip_offline ? "OFF" : "ON");
		tui_printf("  Convert Dir : %-38.38s  Recurse: %s\n",
		           cfg->target_dir, cfg->recursive ? "ON" : "OFF");
		tui_printf("  Extract Dir : %-31.31s  Fmt: %s\n",
		           cfg->extract_dir, chd_extract_fmt_name(cfg->extract_opts.format));
		tui_printf("  Codecs/Hunk : %-20.20s | %u frm   Delete Orig: %s%s\033[0m\n",
		           tui_audio_codec_str(cfg, accel),
		           cfg->opts.frames_per_hunk,
		           (cfg->opts.delete_originals || cfg->opts.delete_if_chd_exists) ? "\033[1;31m" : "",
		           (cfg->opts.delete_originals && cfg->opts.delete_if_chd_exists) ? "ON+EXIST" :
		           cfg->opts.delete_originals ? "ON" :
		           cfg->opts.delete_if_chd_exists ? "EXIST" : "OFF");
		tui_printf("--------------------------------------------------------------------\n");
		tui_printf("  Controls : D-Pad/Arrows = Move   A/Enter = Open Mode%s\n",
		           cfg->core_daemon ? "" : "   Q = Quit");
		tui_printf("  Core OSD : Menu/F12 -> P1 Rip | P2 Convert | P3 Extract CHD\n");
		tui_printf("====================================================================\n");
		tui_flush();

		nav_key_t k = tui_wait_event(in, cfg, accel, NULL, 1);
		if (k == NAV_DAEMON_EXIT) return 1;
		if (k == NAV_OSD_CHANGED) continue;
		if (k == NAV_OSD_TRIG_RIP) {
			if (run_rip_now(in, cfg, accel) != 0) return 1;
			continue;
		}
		if (k == NAV_OSD_TRIG_CONV) {
			if (run_convert_batch_now(in, cfg, accel) != 0) return 1;
			continue;
		}
		if (k == NAV_OSD_TRIG_EXTRACT) {
			if (run_extract_batch_now(in, cfg, accel) != 0) return 1;
			continue;
		}

		if (k == NAV_UP)        sel = (sel + num_items - 1) % num_items;
		else if (k == NAV_DOWN) sel = (sel + 1) % num_items;
		else if (k == NAV_QUIT && !cfg->core_daemon) return 1;
		else if (k == NAV_SELECT) {
			if (sel == 0)      { *page_io = TUI_PAGE_RIP;     return 0; }
			else if (sel == 1) { *page_io = TUI_PAGE_CONVERT; return 0; }
			else if (sel == 2) { *page_io = TUI_PAGE_EXTRACT; return 0; }
			else               return 1;
		}
	}
}

// ============================================================================
// Page 2: SuperDock Optical Disc Ripper Page (for `chd_ripper.sh` & `--ui-rip`)
// ============================================================================

static int run_page_rip(input_ctx_t *in, chd_app_config_t *cfg,
                        accel_backend_t *accel, tui_page_t *page_io) {
	int has_disc = 0;
	disc_identity_t id;
	int disc_tracks = 0;
	uint32_t disc_frames = 0;
	char scan_err[192] = {0};
	int need_disc_scan = 1;
	int sel = 0;
	int first_scan = 1;
	const int num_items = 13;
	char eject_msg[96] = {0};

	for (;;) {
		char fpga_banner[64];
		tui_format_banner(accel, fpga_banner, sizeof(fpga_banner));

		if (need_disc_scan) {
			tui_clear();
			tui_printf("\033[1;36m====================================================================\033[0m\n");
			tui_printf("\033[1;36m  SuperDock Optical Disc Ripper — %s\033[0m\n", fpga_banner);
			tui_printf("\033[1;36m====================================================================\033[0m\n");
			tui_printf("\n  Scanning optical drive %s...\n", cfg->rip_device);
			tui_printf("  Reading TOC, detecting console header, checking Redump title...\n");
			tui_flush();

			cd_drive_t drv;
			memset(&id, 0, sizeof(id));
			scan_err[0] = '\0';
			if (cd_drive_open(&drv, cfg->rip_device, scan_err, sizeof(scan_err)) == 0) {
				disc_identify(&drv, &id);
				disc_resolve_title(&id, cfg->lookup_script, !cfg->rip_offline);
				cue_disc_t tmp_disc;
				cd_drive_to_cue_disc(&drv, "/tmp", id.resolved_title, &tmp_disc);
				disc_tracks = tmp_disc.num_tracks;
				disc_frames = tmp_disc.total_frames;
				cd_drive_close(&drv);
				has_disc = 1;
				if (first_scan && !cfg->core_daemon) {
					sel = 10; // Focus "START DISC RIP" when launched directly with a disc ready!
				}
			} else {
				has_disc = 0;
				disc_tracks = 0;
				disc_frames = 0;
			}
			first_scan = 0;
			need_disc_scan = 0;
		}

		char out_dir[CUE_PATH_MAX] = {0};
		char mode_desc[192] = {0};
		if (has_disc) {
			disc_resolve_rip_dir(&id, cfg->rip_dest_mode, cfg->rip_drive_root, cfg->rip_dest,
			                     out_dir, sizeof(out_dir), mode_desc, sizeof(mode_desc));
		}

		char rip_dest_sum[64];
		format_rip_dest_summary(cfg, rip_dest_sum, sizeof(rip_dest_sum));

		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;36m  SuperDock Optical Disc Ripper — %s\033[0m\n", fpga_banner);
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		if (has_disc) {
			tui_printf("  Disc   : \033[1;33m%.56s\033[0m\n", id.resolved_title);
			tui_printf("  System : \033[1;32m%-14s\033[0m  Serial: %-14.14s  [%d trk, %.0f MiB]\n",
			           id.system_name,
			           id.serial[0] ? id.serial : "(none)",
			           disc_tracks,
			           (double)((uint64_t)disc_frames * 2448ULL) / (1024.0 * 1024.0));
			tui_printf("  Output : %.56s\n", out_dir);
		} else {
			tui_printf("  Disc   : \033[1;33mNo CD-ROM detected in %s\033[0m\n", cfg->rip_device);
			tui_printf("  Status : %.56s\n", scan_err[0] ? scan_err : "Insert a disc and select Rescan");
			tui_printf("  Output : Auto-detected after disc scan (%s)\n", rip_dest_sum);
		}
		tui_printf("--------------------------------------------------------------------\n");

		char labels[13][96];
		snprintf(labels[0], sizeof(labels[0]), "Rip Destination : %.38s [L/R,A]", rip_dest_sum);
		snprintf(labels[1], sizeof(labels[1]), "Engine          : %s",
		         tui_engine_value_str(cfg, accel));
		snprintf(labels[2], sizeof(labels[2]), "Compression     : %s [L/R]",
		         tui_comp_mode_str(cfg, accel));
		snprintf(labels[3], sizeof(labels[3]), "Zstd Level      : L%-2d [L/R -> Hybrid ARM+FPGA]",
		         cfg->opts.zstd_level);
		snprintf(labels[4], sizeof(labels[4]), "Audio Codec     : %s",
		         tui_audio_codec_str(cfg, accel));
		snprintf(labels[5], sizeof(labels[5]), "Hunk Size       : %u frames (%s)",
		         cfg->opts.frames_per_hunk,
		         cfg->opts.frames_per_hunk == 4 ? "9.8 KB, MiSTer fast-seek" : "19.6 KB, chdman std");
		snprintf(labels[6], sizeof(labels[6]), "Eject After Rip : %s", cfg->rip_eject ? "ON" : "OFF");
		snprintf(labels[7], sizeof(labels[7]), "Online Lookup   : %s",
		         cfg->rip_offline ? "OFF (offline header/CD-Text)" : "ON (Redump / MusicBrainz)");
		snprintf(labels[8], sizeof(labels[8]), "Rescan Optical Drive (%.24s)", cfg->rip_device);
		snprintf(labels[9], sizeof(labels[9]), "Eject Optical Tray Now (%.22s)%s",
		         cfg->rip_device, eject_msg);
		snprintf(labels[10], sizeof(labels[10]), "%s",
		         has_disc ? (cfg->force_sw ? ">>> START ARM SW DISC RIP <<<" : ">>> START FPGA DISC RIP <<<")
		                  : (cfg->force_sw ? ">>> SCAN & START ARM DISC RIP <<<" : ">>> SCAN & START FPGA DISC RIP <<<"));
		snprintf(labels[11], sizeof(labels[11]), "Switch to CUE / BIN / ISO Batch Converter ->");
		snprintf(labels[12], sizeof(labels[12]), "%s",
		         (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) ? "Back to Home" : "Quit");

		for (int i = 0; i < num_items; i++) {
			const char *color = "";
			if (i == 1 && cfg->force_sw) color = "\033[1;33m";
			if (i == 10) color = has_disc ? "\033[1;32m" : "\033[1;33m";
			if (i == 11) color = "\033[1;36m";
			if (i == sel) tui_printf("  \033[7m > %-62.62s \033[0m\n", labels[i]);
			else          tui_printf("   %s  %-62.62s\033[0m\n", color, labels[i]);
		}
		tui_printf("--------------------------------------------------------------------\n");
		if (s_reload_notice[0]) {
			tui_printf("  \033[1;33m%.64s\033[0m\n", s_reload_notice);
		} else {
			tui_printf("  D-Pad/Arrows = Move  L/R/A = Change  B = %s\n",
			           (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) ? "Home" : "Quit");
		}
		tui_flush();

		int prev_offline = cfg->rip_offline;
		nav_key_t k = tui_wait_event(in, cfg, accel, NULL, 1);
		if (k == NAV_DAEMON_EXIT) return 1;
		if (k == NAV_OSD_CHANGED) {
			if (cfg->rip_offline != prev_offline) need_disc_scan = 1;
			continue;
		}
		if (k == NAV_OSD_TRIG_RIP) {
			if (run_rip_now(in, cfg, accel) != 0) return 1;
			need_disc_scan = 1;
			continue;
		}
		if (k == NAV_OSD_TRIG_CONV) {
			if (run_convert_batch_now(in, cfg, accel) != 0) return 1;
			continue;
		}
		if (k == NAV_OSD_TRIG_EXTRACT) {
			if (run_extract_batch_now(in, cfg, accel) != 0) return 1;
			continue;
		}

		if (k == NAV_UP)        sel = (sel + num_items - 1) % num_items;
		else if (k == NAV_DOWN) sel = (sel + 1) % num_items;
		else if (k == NAV_BACK) {
			if (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) {
				*page_io = TUI_PAGE_HOME;
				return 0;
			}
			return 1;
		} else if (k == NAV_QUIT && !cfg->core_daemon) {
			return 1;
		} else if (k == NAV_LEFT || k == NAV_RIGHT || k == NAV_SELECT) {
			if (sel == 0) {
				if (k == NAV_LEFT)       cycle_rip_dest(cfg, -1);
				else if (k == NAV_RIGHT) cycle_rip_dest(cfg, +1);
				else if (choose_rip_dest(in, cfg, accel) != 0) return 1;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 1) {
				if (accel && accel->fpga_detected) {
					cfg->force_sw = !cfg->force_sw;
					tui_sync_comp_backend(in, cfg, accel, 1);
				}
			} else if (sel == 2) {
				int delta = (k == NAV_LEFT) ? -1 : +1;
				int nm = ((int)cfg->opts.comp_mode + delta + (int)COMP_MODE_COUNT) % (int)COMP_MODE_COUNT;
				chd_comp_mode_apply(&cfg->opts, (chd_comp_mode_t)nm);
				tui_sync_comp_backend(in, cfg, accel, 1);
			} else if (sel == 3) {
				int delta = (k == NAV_LEFT) ? -1 : +1;
				int nl = cfg->opts.zstd_level + delta;
				if (nl < 1) nl = 19;
				if (nl > 19) nl = 1;
				chd_comp_level_apply(&cfg->opts, nl); // Auto-switches to Hybrid!
				tui_sync_comp_backend(in, cfg, accel, 1);
			} else if (sel == 4) {
				cfg->opts.audio_codec = (cfg->opts.audio_codec == AUDIO_CODEC_FLAC)
				                      ? AUDIO_CODEC_ZSTD : AUDIO_CODEC_FLAC;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 5) {
				cfg->opts.frames_per_hunk = (cfg->opts.frames_per_hunk == 8) ? 4 : 8;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 6) {
				cfg->rip_eject = !cfg->rip_eject;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 7) {
				cfg->rip_offline = !cfg->rip_offline;
				need_disc_scan = 1;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 8 && k == NAV_SELECT) {
				eject_msg[0] = '\0';
				need_disc_scan = 1;
			} else if (sel == 9 && k == NAV_SELECT) {
				if (cd_drive_eject(cfg->rip_device) == 0) {
					snprintf(eject_msg, sizeof(eject_msg), " [Ejected]");
					has_disc = 0;
					snprintf(scan_err, sizeof(scan_err), "Tray ejected — insert next disc & Rescan");
				} else {
					snprintf(eject_msg, sizeof(eject_msg), " [Failed]");
				}
			} else if (sel == 10 && k == NAV_SELECT) {
				eject_msg[0] = '\0';
				if (run_rip_now(in, cfg, accel) != 0) return 1;
				need_disc_scan = 1;
			} else if (sel == 11 && k == NAV_SELECT) {
				*page_io = TUI_PAGE_CONVERT;
				return 0;
			} else if (sel == 12 && k == NAV_SELECT) {
				if (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) {
					*page_io = TUI_PAGE_HOME;
					return 0;
				}
				return 1;
			}
		}
	}
}

// ============================================================================
// Page 3: CUE / BIN / ISO Batch Converter Page (for `chd_converter.sh`)
// ============================================================================

static int run_page_convert(input_ctx_t *in, chd_app_config_t *cfg,
                            accel_backend_t *accel, tui_page_t *page_io) {
	int sel = 0;
	const int num_items = 13;
	cue_list_t scan;
	memset(&scan, 0, sizeof(scan));
	int need_rescan = 1;

	for (;;) {
		char fpga_banner[64];
		tui_format_banner(accel, fpga_banner, sizeof(fpga_banner));

		if (need_rescan) {
			cue_list_free(&scan);
			cue_scan_dir(cfg->target_dir, cfg->recursive, &scan);
			need_rescan = 0;
		}

		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;36m  CUE / BIN / ISO Batch Converter — %s\033[0m\n", fpga_banner);
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Controls: D-Pad/Arrows = Move   A/Enter = Toggle/Select   B = %s\n",
		           (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) ? "Home" : "Quit");
		tui_printf("--------------------------------------------------------------------\n");

		char labels[13][96];
		snprintf(labels[0], sizeof(labels[0]), "Target Folder       : %.40s", cfg->target_dir);
		snprintf(labels[1], sizeof(labels[1]), "Recursive Subfolders: %s", cfg->recursive ? "ON" : "OFF");
		snprintf(labels[2], sizeof(labels[2]), "Engine              : %s",
		         tui_engine_value_str(cfg, accel));
		snprintf(labels[3], sizeof(labels[3]), "Compression         : %s [L/R]",
		         tui_comp_mode_str(cfg, accel));
		snprintf(labels[4], sizeof(labels[4]), "Zstd Level          : L%-2d [L/R -> Hybrid ARM+FPGA]",
		         cfg->opts.zstd_level);
		snprintf(labels[5], sizeof(labels[5]), "Audio Track Codec   : %s",
		         tui_audio_codec_str(cfg, accel));
		snprintf(labels[6], sizeof(labels[6]), "Hunk Size           : %u frames (%s)",
		         cfg->opts.frames_per_hunk,
		         cfg->opts.frames_per_hunk == 4 ? "9.8 KB, MiSTer fast-seek" : "19.6 KB, chdman std");
		snprintf(labels[7], sizeof(labels[7]), "Delete Originals    : %s",
		         cfg->opts.delete_originals ? "ON (ONLY after full libchdr verify!)" : "OFF (keep .bin/.cue/.iso)");
		snprintf(labels[8], sizeof(labels[8]), "Delete If CHD Exists: %s",
		         cfg->opts.delete_if_chd_exists ? "ON (verify existing .chd first!)" : "OFF (skip & keep originals)");
		snprintf(labels[9], sizeof(labels[9]), ">>> START CONVERSION (%zu .cue/.iso disc%s found) <<<",
		         scan.count, scan.count == 1 ? "" : "s");
		snprintf(labels[10], sizeof(labels[10]), "Switch to CHD Extractor (.chd -> .cue/.bin/.iso) ->");
		snprintf(labels[11], sizeof(labels[11]), "Switch to SuperDock Optical Disc Ripper ->");
		snprintf(labels[12], sizeof(labels[12]), "%s",
		         (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) ? "Back to Home" : "Quit");

		for (int i = 0; i < num_items; i++) {
			const char *color = "";
			if (i == 2 && cfg->force_sw)                  color = "\033[1;33m";
			if (i == 7 && cfg->opts.delete_originals)     color = "\033[1;31m";
			if (i == 8 && cfg->opts.delete_if_chd_exists) color = "\033[1;31m";
			if (i == 9 && scan.count > 0)                 color = "\033[1;32m";
			if (i == 10)                                  color = "\033[1;35m";
			if (i == 11)                                  color = "\033[1;36m";
			if (i == sel) tui_printf("  \033[7m > %-62.62s \033[0m\n", labels[i]);
			else          tui_printf("   %s  %-62.62s\033[0m\n", color, labels[i]);
		}
		tui_printf("--------------------------------------------------------------------\n");
		if (s_reload_notice[0]) {
			tui_printf("  \033[1;33m%.64s\033[0m\n", s_reload_notice);
		} else {
			tui_printf("  CHDs are created next to each source .cue/.iso (%s).\n",
			           cfg->opts.delete_if_chd_exists ? "existing verified->clean" : "existing skipped");
		}
		tui_flush();

		nav_key_t k = tui_wait_event(in, cfg, accel, &need_rescan, 1);
		if (k == NAV_DAEMON_EXIT) { cue_list_free(&scan); return 1; }
		if (k == NAV_OSD_CHANGED) continue;
		if (k == NAV_OSD_TRIG_RIP) {
			if (run_rip_now(in, cfg, accel) != 0) { cue_list_free(&scan); return 1; }
			need_rescan = 1;
			continue;
		}
		if (k == NAV_OSD_TRIG_CONV) {
			if (run_convert_batch_now(in, cfg, accel) != 0) { cue_list_free(&scan); return 1; }
			need_rescan = 1;
			continue;
		}
		if (k == NAV_OSD_TRIG_EXTRACT) {
			if (run_extract_batch_now(in, cfg, accel) != 0) { cue_list_free(&scan); return 1; }
			need_rescan = 1;
			continue;
		}

		if (k == NAV_UP)        sel = (sel + num_items - 1) % num_items;
		else if (k == NAV_DOWN) sel = (sel + 1) % num_items;
		else if (k == NAV_BACK) {
			cue_list_free(&scan);
			if (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) {
				*page_io = TUI_PAGE_HOME;
				return 0;
			}
			return 1;
		} else if (k == NAV_QUIT && !cfg->core_daemon) {
			cue_list_free(&scan);
			return 1;
		} else if (k == NAV_LEFT || k == NAV_RIGHT || k == NAV_SELECT) {
			if (sel == 0 && k == NAV_SELECT) {
				if (browse_folder(in, cfg, accel, cfg->target_dir, sizeof(cfg->target_dir)) != 0) {
					cue_list_free(&scan);
					return 1;
				}
				need_rescan = 1;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 1) {
				cfg->recursive = !cfg->recursive;
				need_rescan = 1;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 2) {
				if (accel && accel->fpga_detected) {
					cfg->force_sw = !cfg->force_sw;
					tui_sync_comp_backend(in, cfg, accel, 1);
				}
			} else if (sel == 3) {
				int delta = (k == NAV_LEFT) ? -1 : +1;
				int nm = ((int)cfg->opts.comp_mode + delta + (int)COMP_MODE_COUNT) % (int)COMP_MODE_COUNT;
				chd_comp_mode_apply(&cfg->opts, (chd_comp_mode_t)nm);
				tui_sync_comp_backend(in, cfg, accel, 1);
			} else if (sel == 4) {
				int delta = (k == NAV_LEFT) ? -1 : +1;
				int nl = cfg->opts.zstd_level + delta;
				if (nl < 1) nl = 19;
				if (nl > 19) nl = 1;
				chd_comp_level_apply(&cfg->opts, nl); // Auto-switches to Hybrid!
				tui_sync_comp_backend(in, cfg, accel, 1);
			} else if (sel == 5) {
				cfg->opts.audio_codec = (cfg->opts.audio_codec == AUDIO_CODEC_FLAC)
				                      ? AUDIO_CODEC_ZSTD : AUDIO_CODEC_FLAC;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 6) {
				cfg->opts.frames_per_hunk = (cfg->opts.frames_per_hunk == 8) ? 4 : 8;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 7) {
				cfg->opts.delete_originals = !cfg->opts.delete_originals;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 8) {
				cfg->opts.delete_if_chd_exists = !cfg->opts.delete_if_chd_exists;
			} else if (sel == 9 && k == NAV_SELECT) {
				if (run_convert_batch_now(in, cfg, accel) != 0) {
					cue_list_free(&scan);
					return 1;
				}
				need_rescan = 1;
			} else if (sel == 10 && k == NAV_SELECT) {
				cue_list_free(&scan);
				*page_io = TUI_PAGE_EXTRACT;
				return 0;
			} else if (sel == 11 && k == NAV_SELECT) {
				cue_list_free(&scan);
				*page_io = TUI_PAGE_RIP;
				return 0;
			} else if (sel == 12 && k == NAV_SELECT) {
				cue_list_free(&scan);
				if (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) {
					*page_io = TUI_PAGE_HOME;
					return 0;
				}
				return 1;
			}
		}
	}
}

// ============================================================================
// Page 4: CHD Extractor / Decompressor Page (`--ui-extract` & Home [3])
// ============================================================================

static int run_page_extract(input_ctx_t *in, chd_app_config_t *cfg,
                            accel_backend_t *accel, tui_page_t *page_io) {
	int sel = 0;
	const int num_items = 9;
	cue_list_t scan;
	memset(&scan, 0, sizeof(scan));
	int need_rescan = 1;

	for (;;) {
		char fpga_banner[64];
		tui_format_banner(accel, fpga_banner, sizeof(fpga_banner));

		if (need_rescan) {
			cue_list_free(&scan);
			chd_scan_dir(cfg->extract_dir, cfg->extract_recursive, &scan);
			need_rescan = 0;
		}

		tui_clear();
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("\033[1;36m  CHD Extractor (.chd -> .cue/.bin/.iso) — %s\033[0m\n", fpga_banner);
		tui_printf("\033[1;36m====================================================================\033[0m\n");
		tui_printf("  Controls: D-Pad/Arrows = Move   A/Enter = Toggle/Select   B = %s\n",
		           (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) ? "Home" : "Quit");
		tui_printf("--------------------------------------------------------------------\n");

		char labels[9][96];
		snprintf(labels[0], sizeof(labels[0]), "Source Folder       : %.40s", cfg->extract_dir);
		snprintf(labels[1], sizeof(labels[1]), "Recursive Subfolders: %s", cfg->extract_recursive ? "ON" : "OFF");
		snprintf(labels[2], sizeof(labels[2]), "Engine              : %s",
		         tui_extract_engine_str(cfg, accel));
		snprintf(labels[3], sizeof(labels[3]), "Output Format       : %s",
		         chd_extract_fmt_name(cfg->extract_opts.format));
		snprintf(labels[4], sizeof(labels[4]), "Overwrite Existing  : %s",
		         cfg->extract_opts.overwrite ? "ON (replace existing .cue/.iso)" : "OFF (skip existing)");
		snprintf(labels[5], sizeof(labels[5]), "Delete Source CHD   : %s",
		         cfg->extract_opts.delete_chd ? "ON (ONLY after rawsha1 verify!)" : "OFF (keep source .chd)");
		snprintf(labels[6], sizeof(labels[6]), ">>> START EXTRACTION (%zu .chd file%s found) <<<",
		         scan.count, scan.count == 1 ? "" : "s");
		snprintf(labels[7], sizeof(labels[7]), "Switch to CUE / BIN / ISO Batch Converter ->");
		snprintf(labels[8], sizeof(labels[8]), "%s",
		         (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) ? "Back to Home" : "Quit");

		for (int i = 0; i < num_items; i++) {
			const char *color = "";
			if (i == 2 && cfg->force_sw)                 color = "\033[1;33m";
			if (i == 5 && cfg->extract_opts.delete_chd)  color = "\033[1;31m";
			if (i == 6 && scan.count > 0)                color = "\033[1;32m";
			if (i == 7)                                  color = "\033[1;36m";
			if (i == sel) tui_printf("  \033[7m > %-62.62s \033[0m\n", labels[i]);
			else          tui_printf("   %s  %-62.62s\033[0m\n", color, labels[i]);
		}
		tui_printf("--------------------------------------------------------------------\n");
		tui_printf("  Extracts alongside each .chd (ISO auto-falls back on audio).\n");
		tui_flush();

		nav_key_t k = tui_wait_event(in, cfg, accel, &need_rescan, 1);
		if (k == NAV_DAEMON_EXIT) { cue_list_free(&scan); return 1; }
		if (k == NAV_OSD_CHANGED) continue;
		if (k == NAV_OSD_TRIG_RIP) {
			if (run_rip_now(in, cfg, accel) != 0) { cue_list_free(&scan); return 1; }
			continue;
		}
		if (k == NAV_OSD_TRIG_CONV) {
			if (run_convert_batch_now(in, cfg, accel) != 0) { cue_list_free(&scan); return 1; }
			continue;
		}
		if (k == NAV_OSD_TRIG_EXTRACT) {
			if (run_extract_batch_now(in, cfg, accel) != 0) { cue_list_free(&scan); return 1; }
			need_rescan = 1;
			continue;
		}

		if (k == NAV_UP)        sel = (sel + num_items - 1) % num_items;
		else if (k == NAV_DOWN) sel = (sel + 1) % num_items;
		else if (k == NAV_BACK) {
			cue_list_free(&scan);
			if (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) {
				*page_io = TUI_PAGE_HOME;
				return 0;
			}
			return 1;
		} else if (k == NAV_QUIT && !cfg->core_daemon) {
			cue_list_free(&scan);
			return 1;
		} else if (k == NAV_LEFT || k == NAV_RIGHT || k == NAV_SELECT) {
			if (sel == 0 && k == NAV_SELECT) {
				if (browse_folder(in, cfg, accel, cfg->extract_dir, sizeof(cfg->extract_dir)) != 0) {
					cue_list_free(&scan);
					return 1;
				}
				need_rescan = 1;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 1) {
				cfg->extract_recursive = !cfg->extract_recursive;
				need_rescan = 1;
			} else if (sel == 2) {
				if (accel && accel->fpga_detected) {
					cfg->force_sw = !cfg->force_sw;
					accel_set_force_sw(accel, cfg->force_sw);
					tui_push_osd(in, cfg, accel);
				}
			} else if (sel == 3) {
				int f = (int)cfg->extract_opts.format;
				f = (k == NAV_LEFT) ? ((f + 2) % 3) : ((f + 1) % 3);
				cfg->extract_opts.format = (chd_extract_fmt_t)f;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 4) {
				cfg->extract_opts.overwrite = !cfg->extract_opts.overwrite;
			} else if (sel == 5) {
				cfg->extract_opts.delete_chd = !cfg->extract_opts.delete_chd;
				tui_push_osd(in, cfg, accel);
			} else if (sel == 6 && k == NAV_SELECT) {
				if (run_extract_batch_now(in, cfg, accel) != 0) {
					cue_list_free(&scan);
					return 1;
				}
				need_rescan = 1;
			} else if (sel == 7 && k == NAV_SELECT) {
				cue_list_free(&scan);
				*page_io = TUI_PAGE_CONVERT;
				return 0;
			} else if (sel == 8 && k == NAV_SELECT) {
				cue_list_free(&scan);
				if (cfg->start_page == TUI_PAGE_HOME || cfg->core_daemon) {
					*page_io = TUI_PAGE_HOME;
					return 0;
				}
				return 1;
			}
		}
	}
}

// ============================================================================
// Main TUI Entry Point
// ============================================================================

int tui_run(chd_app_config_t *cfg, accel_backend_t *accel) {
	s_got_signal = 0;
	signal(SIGINT,  tui_sig_handler);
	signal(SIGTERM, tui_sig_handler);

	s_tui_accel  = accel;
	s_stdout_tty = isatty(STDOUT_FILENO);

	int use_fpga_pad = (accel && accel->fpga_has_video &&
	                    (accel->fpga_ver_maj > 1 || (accel->fpga_ver_maj == 1 && accel->fpga_ver_min >= 3)));

	input_ctx_t in;
	input_init(&in, use_fpga_pad);

	// Read initial MiSTer Core OSD switches and clear any stale trigger/pad edges
	if (accel && accel->fpga_has_video && accel_fpga_alive(accel)) {
		uint32_t osd = 0;
		uint16_t jlive = 0, jedge = 0;
		uint8_t trigs = 0;
		if (accel_read_osd_pad(accel, &osd, &trigs, &jlive, &jedge) == 0) {
			tui_apply_osd_bits(cfg, osd, 0, 1, NULL);
			in.last_osd  = osd;
			in.osd_valid = 1;
			tui_sync_comp_backend(&in, cfg, accel, 1);
		}
	}

	if (s_stdout_tty) {
		printf("\033[?25l"); // hide cursor
		fflush(stdout);
	}

	tui_page_t page = cfg->start_page;
	for (;;) {
		int exit_tui = 0;
		if (page == TUI_PAGE_HOME) {
			exit_tui = run_page_home(&in, cfg, accel, &page);
		} else if (page == TUI_PAGE_RIP) {
			exit_tui = run_page_rip(&in, cfg, accel, &page);
		} else if (page == TUI_PAGE_EXTRACT) {
			exit_tui = run_page_extract(&in, cfg, accel, &page);
		} else {
			exit_tui = run_page_convert(&in, cfg, accel, &page);
		}
		if (exit_tui) break;
	}

	if (s_stdout_tty) {
		printf("\033[?25h\033[2J\033[H");
		fflush(stdout);
	}
	input_close(&in);
	s_tui_accel = NULL;
	return 0;
}
