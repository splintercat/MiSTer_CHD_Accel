#define _GNU_SOURCE
#include "tui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include "cd_ripper.h"
#include "cue_parser.h"
#include "disc_id.h"
#include "telemetry.h"

// ============================================================================
// Input abstraction: keyboard (termios) + Linux evdev gamepads (SuperStation)
// ============================================================================

typedef enum {
	NAV_NONE = 0,
	NAV_UP,
	NAV_DOWN,
	NAV_LEFT,
	NAV_RIGHT,
	NAV_SELECT,
	NAV_BACK,
	NAV_QUIT
} nav_key_t;

#define MAX_EVDEV_FDS 8

typedef struct {
	int            ev_fds[MAX_EVDEV_FDS];
	int            num_ev;
	struct termios orig_term;
	int            term_raw;
	int            hat_x;
	int            hat_y;
} input_ctx_t;

static void input_init(input_ctx_t *in) {
	memset(in, 0, sizeof(*in));
	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &in->orig_term) == 0) {
		struct termios raw = in->orig_term;
		raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
		raw.c_cc[VMIN]  = 0;
		raw.c_cc[VTIME] = 0;
		if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
			in->term_raw = 1;
		}
	}

	// Open available /dev/input/event* devices non-blocking for controller support
	DIR *d = opendir("/dev/input");
	if (d) {
		struct dirent *ent;
		while ((ent = readdir(d)) != NULL && in->num_ev < MAX_EVDEV_FDS) {
			if (strncmp(ent->d_name, "event", 5) != 0) continue;
			char path[128];
			snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
			int fd = open(path, O_RDONLY | O_NONBLOCK);
			if (fd >= 0) {
				in->ev_fds[in->num_ev++] = fd;
			}
		}
		closedir(d);
	}
}

static void input_close(input_ctx_t *in) {
	if (in->term_raw) {
		tcsetattr(STDIN_FILENO, TCSANOW, &in->orig_term);
		in->term_raw = 0;
	}
	for (int i = 0; i < in->num_ev; i++) {
		close(in->ev_fds[i]);
	}
	in->num_ev = 0;
}

static nav_key_t input_poll(input_ctx_t *in, int timeout_ms) {
	struct pollfd pfds[1 + MAX_EVDEV_FDS];
	pfds[0].fd     = STDIN_FILENO;
	pfds[0].events = POLLIN;
	for (int i = 0; i < in->num_ev; i++) {
		pfds[1 + i].fd     = in->ev_fds[i];
		pfds[1 + i].events = POLLIN;
	}

	int r = poll(pfds, (nfds_t)(1 + in->num_ev), timeout_ms);
	if (r <= 0) return NAV_NONE;

	// 1. Keyboard input
	if (pfds[0].revents & POLLIN) {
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
				// Escape sequence (arrow keys) or plain ESC
				struct pollfd ep = { STDIN_FILENO, POLLIN, 0 };
				if (poll(&ep, 1, 25) > 0) {
					unsigned char seq[2] = {0, 0};
					if (read(STDIN_FILENO, &seq[0], 1) == 1 && seq[0] == '[' &&
					    read(STDIN_FILENO, &seq[1], 1) == 1) {
						if (seq[1] == 'A') return NAV_UP;
						if (seq[1] == 'B') return NAV_DOWN;
						if (seq[1] == 'C') return NAV_RIGHT;
						if (seq[1] == 'D') return NAV_LEFT;
					}
					return NAV_NONE;
				}
				return NAV_BACK;
			}
		}
	}

	// 2. Gamepad / evdev input
	for (int i = 0; i < in->num_ev; i++) {
		if (!(pfds[1 + i].revents & POLLIN)) continue;
		struct input_event ev;
		while (read(in->ev_fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
			if (ev.type == EV_KEY && ev.value == 1) {
				switch (ev.code) {
					case KEY_UP:
					case BTN_DPAD_UP:    return NAV_UP;
					case KEY_DOWN:
					case BTN_DPAD_DOWN:  return NAV_DOWN;
					case KEY_LEFT:
					case BTN_DPAD_LEFT:  return NAV_LEFT;
					case KEY_RIGHT:
					case BTN_DPAD_RIGHT: return NAV_RIGHT;
					case BTN_SOUTH:      // PlayStation Cross / Xbox A
					case BTN_TRIGGER:
					case KEY_ENTER:
					case KEY_SPACE:      return NAV_SELECT;
					case BTN_EAST:       // PlayStation Circle / Xbox B
					case KEY_ESC:
					case KEY_BACKSPACE:  return NAV_BACK;
					case BTN_START:      return NAV_SELECT;
					case BTN_SELECT:     return NAV_QUIT;
					default: break;
				}
			} else if (ev.type == EV_ABS) {
				if (ev.code == ABS_HAT0Y) {
					int prev = in->hat_y;
					in->hat_y = ev.value;
					if (prev == 0 && ev.value < 0) return NAV_UP;
					if (prev == 0 && ev.value > 0) return NAV_DOWN;
				} else if (ev.code == ABS_HAT0X) {
					int prev = in->hat_x;
					in->hat_x = ev.value;
					if (prev == 0 && ev.value < 0) return NAV_LEFT;
					if (prev == 0 && ev.value > 0) return NAV_RIGHT;
				}
			}
		}
	}
	return NAV_NONE;
}

// ============================================================================
// ANSI Terminal Helpers
// ============================================================================

static void term_clear(void) {
	printf("\033[2J\033[H");
}

static void draw_bar(double pct, int width) {
	if (pct < 0.0) pct = 0.0;
	if (pct > 100.0) pct = 100.0;
	int filled = (int)((pct / 100.0) * (double)width + 0.5);
	putchar('[');
	for (int i = 0; i < width; i++) {
		putchar(i < filled ? '#' : '.');
	}
	putchar(']');
}

// ============================================================================
// Folder Browser Sub-Screen
// ============================================================================

static int cmp_dir_name(const void *a, const void *b) {
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void browse_folder(input_ctx_t *in, char *cur_dir, size_t cur_dir_sz) {
	int sel = 0;
	int scroll = 0;
	const int max_vis = 14;

	for (;;) {
		// Gather subdirectories
		char *entries[512];
		int count = 0;
		entries[count++] = strdup("[USE THIS FOLDER]");
		if (strcmp(cur_dir, "/") != 0) {
			entries[count++] = strdup("..");
		}

		DIR *d = opendir(cur_dir);
		if (d) {
			struct dirent *ent;
			char full[CUE_PATH_MAX];
			int first_sub = count;
			while ((ent = readdir(d)) != NULL && count < 512) {
				if (ent->d_name[0] == '.') continue;
				snprintf(full, sizeof(full), "%s/%s",
				         (strcmp(cur_dir, "/") == 0) ? "" : cur_dir, ent->d_name);
				struct stat st;
				if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
					entries[count++] = strdup(ent->d_name);
				}
			}
			closedir(d);
			if (count - first_sub > 1) {
				qsort(&entries[first_sub], (size_t)(count - first_sub), sizeof(char *), cmp_dir_name);
			}
		}

		if (sel >= count) sel = count - 1;
		if (sel < 0) sel = 0;
		if (sel < scroll) scroll = sel;
		if (sel >= scroll + max_vis) scroll = sel - max_vis + 1;

		term_clear();
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("\033[1;36m  Select Target Folder  (D-Pad/Arrows, A/Enter=Open, B/Esc=Done)\033[0m\n");
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("  Current: \033[1;33m%s\033[0m\n", cur_dir);
		printf("--------------------------------------------------------------------\n");

		for (int i = scroll; i < count && i < scroll + max_vis; i++) {
			if (i == sel) printf("  \033[7m > %-62s \033[0m\n", entries[i]);
			else          printf("     %-62s\n", entries[i]);
		}
		printf("--------------------------------------------------------------------\n");
		printf("  Showing %d..%d of %d folders\n", scroll + 1,
		       (scroll + max_vis < count) ? scroll + max_vis : count, count);
		fflush(stdout);

		nav_key_t k = input_poll(in, 250);
		int done = 0;
		if (k == NAV_UP && sel > 0) sel--;
		else if (k == NAV_DOWN && sel + 1 < count) sel++;
		else if (k == NAV_BACK || k == NAV_QUIT) done = 1;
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
		if (done) break;
	}
}

// ============================================================================
// Live Conversion Screen + Bottleneck Visualizer
// ============================================================================

typedef struct {
	size_t      disc_idx;
	size_t      disc_total;
	const char *disc_name;
	const char *fpga_banner;
} tui_prog_ctx_t;

static void tui_progress_cb(const char *phase, uint32_t done, uint32_t total,
                            const chd_telemetry_t *t, void *userdata) {
	tui_prog_ctx_t *p = (tui_prog_ctx_t *)userdata;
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

	double done_mb = (double)done * ((double)t->raw_bytes_in / (double)(total ? total : 1)) / (1024.0 * 1024.0);
	double speed   = (conv_ns > 1000000ULL) ? (done_mb / ((double)conv_ns / 1e9)) : 0.0;

	term_clear();
	printf("\033[1;36m====================================================================\033[0m\n");
	printf("\033[1;36m  MiSTer CHD (cdzs) Converter — %s\033[0m\n", p->fpga_banner);
	printf("\033[1;36m====================================================================\033[0m\n");
	printf("  Disc [%zu / %zu]: \033[1;37m%.50s\033[0m\n", p->disc_idx + 1, p->disc_total, p->disc_name);
	printf("  Phase       : \033[1;32m%-12s\033[0m  Speed: \033[1;33m%5.2f MiB/s\033[0m\n", phase, speed);
	printf("  Progress    : ");
	draw_bar(pct, 36);
	printf(" %5.1f%% (%u/%u)\n", pct, done, total);
	printf("--------------------------------------------------------------------\n");
	printf("  \033[1;33mLIVE BOTTLENECK: %-12s (%4.1f%% of conversion time)\033[0m\n", dom, dom_pct);
	printf("--------------------------------------------------------------------\n");
	printf("  Disk Read   : "); draw_bar(rd_p, 26); printf(" %5.1f%% (%5.1fs)\n", rd_p, (double)t->disk_read_ns / 1e9);
	printf("  Disk Write  : "); draw_bar(wr_p, 26); printf(" %5.1f%% (%5.1fs)\n", wr_p, (double)t->disk_write_ns / 1e9);
	printf("  ARM Zstd    : "); draw_bar(zs_p, 26); printf(" %5.1f%% (%5.1fs)\n", zs_p, (double)t->zstd_arm_ns / 1e9);
	printf("  ARM FLAC    : "); draw_bar(fl_p, 26); printf(" %5.1f%% (%5.1fs)\n", fl_p, (double)t->flac_arm_ns / 1e9);
	printf("  ARM SHA-1   : "); draw_bar(sh_p, 26); printf(" %5.1f%% (%5.1fs)\n", sh_p, (double)t->sha1_arm_ns / 1e9);
	printf("  ARM ECC     : "); draw_bar(ec_p, 26); printf(" %5.1f%% (%5.1fs)\n", ec_p, (double)t->prep_ecc_ns / 1e9);
	printf("  FPGA Wait   : "); draw_bar(fp_p, 26); printf(" %5.1f%% (%5.1fs)\n", fp_p, (double)t->fpga_wait_ns / 1e9);
	printf("====================================================================\n");
	fflush(stdout);
}

// ============================================================================
// Rip Destination Picker & Cycling Helpers (MiSTer Priority / Drive / Explicit)
// ============================================================================

static void format_rip_dest_summary(const chd_app_config_t *cfg, char *out, size_t out_sz) {
	if (cfg->rip_dest_mode == RIP_DEST_MISTER_AUTO) {
		snprintf(out, out_sz, "Auto (MiSTer Priority)");
	} else if (cfg->rip_dest_mode == RIP_DEST_DRIVE) {
		snprintf(out, out_sz, "Drive: %.26s (+Auto-Sys)", cfg->rip_drive_root);
	} else {
		const char *p = cfg->rip_dest[0] ? cfg->rip_dest : cfg->target_dir;
		snprintf(out, out_sz, "Explicit: %.32s", p);
	}
}

static void cycle_rip_dest(chd_app_config_t *cfg, int step) {
	rip_drive_info_t drives[RIP_MAX_DRIVES];
	int nd = disc_enumerate_mister_drives(drives, RIP_MAX_DRIVES);
	// Options: [0] = Auto, [1..nd] = each drive, [nd+1] = Explicit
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

static void choose_rip_dest(input_ctx_t *in, chd_app_config_t *cfg) {
	rip_drive_info_t drives[RIP_MAX_DRIVES];
	int nd = disc_enumerate_mister_drives(drives, RIP_MAX_DRIVES);
	int total = nd + 2; // 0=Auto, 1..nd=Drives, nd+1=Explicit Browse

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
		term_clear();
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("\033[1;36m  Select SuperDock Rip Destination  (A/Enter=Choose, B/Esc=Back)\033[0m\n");
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("  MiSTer priority order: usb0..5 -> network -> fat/cifs -> fat\n");
		printf("--------------------------------------------------------------------\n");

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
			if (i == sel) printf("  \033[7m > %-62s \033[0m\n", line);
			else          printf("     %-62s\n", line);
		}
		printf("--------------------------------------------------------------------\n");
		fflush(stdout);

		nav_key_t k = input_poll(in, 250);
		if (k == NAV_UP)        sel = (sel + total - 1) % total;
		else if (k == NAV_DOWN) sel = (sel + 1) % total;
		else if (k == NAV_BACK || k == NAV_QUIT) break;
		else if (k == NAV_SELECT) {
			if (sel == 0) {
				cfg->rip_dest_mode = RIP_DEST_MISTER_AUTO;
				break;
			} else if (sel <= nd) {
				cfg->rip_dest_mode = RIP_DEST_DRIVE;
				snprintf(cfg->rip_drive_root, sizeof(cfg->rip_drive_root), "%s", drives[sel - 1].root_path);
				break;
			} else {
				if (!cfg->rip_dest[0]) {
					snprintf(cfg->rip_dest, sizeof(cfg->rip_dest), "%s", cfg->target_dir);
				}
				browse_folder(in, cfg->rip_dest, sizeof(cfg->rip_dest));
				cfg->rip_dest_mode = RIP_DEST_EXPLICIT;
				break;
			}
		}
	}
}

static void tui_rip_superdock(input_ctx_t *in, chd_app_config_t *cfg,
                              accel_backend_t *accel, const char *fpga_banner) {
	term_clear();
	printf("\033[1;36m====================================================================\033[0m\n");
	printf("\033[1;36m  SuperDock Optical Disc Ripper — Scanning Drive...\033[0m\n");
	printf("\033[1;36m====================================================================\033[0m\n");
	printf("  Device : %s\n", cfg->rip_device);
	printf("  Reading TOC, identifying console, and checking Redump database...\n");
	fflush(stdout);

	cd_drive_t drv;
	char err[256] = {0};
	if (cd_drive_open(&drv, cfg->rip_device, err, sizeof(err)) != 0) {
		printf("\n  \033[1;31mERROR: %s\033[0m\n", err);
		printf("\n  Insert a CD-ROM into the SuperDock and try again.\n");
		printf("  Press any key / button to return...\n");
		fflush(stdout);
		while (input_poll(in, 250) == NAV_NONE) {}
		return;
	}

	disc_identity_t id;
	disc_identify(&drv, &id);
	disc_resolve_title(&id, cfg->lookup_script, !cfg->rip_offline);

	char out_dir[CUE_PATH_MAX];
	char mode_desc[192];
	cue_disc_t disc;

	// Confirmation screen (default selected on START FPGA RIP; Row 0 lets user change drive/path!)
	int confirmed = 0;
	int csel = 1;
	for (;;) {
		disc_resolve_rip_dir(&id, cfg->rip_dest_mode, cfg->rip_drive_root, cfg->rip_dest,
		                     out_dir, sizeof(out_dir), mode_desc, sizeof(mode_desc));
		cd_drive_to_cue_disc(&drv, out_dir, id.resolved_title, &disc);

		term_clear();
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("\033[1;36m  SuperDock Disc Identified — Ready to Rip\033[0m\n");
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("  System      : \033[1;32m%s\033[0m  (Folder: %s)\n", id.system_name, id.mister_folder);
		printf("  Serial      : %s\n", id.serial[0] ? id.serial : "(none)");
		printf("  Game Title  : \033[1;33m%s\033[0m\n", id.resolved_title);
		printf("  Title Source: %s\n", id.lookup_source);
		printf("  Tracks      : %d | Frames: %u (%.2f MiB raw)\n",
		       disc.num_tracks, disc.total_frames,
		       (double)((uint64_t)disc.total_frames * 2448ULL) / (1024.0 * 1024.0));
		printf("  Dest Mode   : %s\n", mode_desc);
		printf("  Output CHD  : %s/%s.chd\n", out_dir, id.resolved_title);
		printf("--------------------------------------------------------------------\n");

		char dest_sum[64];
		format_rip_dest_summary(cfg, dest_sum, sizeof(dest_sum));
		char clabels[3][96];
		snprintf(clabels[0], sizeof(clabels[0]), "Rip Destination : %s  [L/R or A=Pick]", dest_sum);
		snprintf(clabels[1], sizeof(clabels[1]), ">>> START FPGA RIP <<<");
		snprintf(clabels[2], sizeof(clabels[2]), "Cancel");

		for (int i = 0; i < 3; i++) {
			const char *color = (i == 1) ? "\033[1;32m" : "";
			if (i == csel) printf("  \033[7m > %-62s \033[0m\n", clabels[i]);
			else           printf("   %s  %-62s\033[0m\n", color, clabels[i]);
		}
		printf("====================================================================\n");
		fflush(stdout);

		nav_key_t k = input_poll(in, 250);
		if (k == NAV_UP)        csel = (csel + 2) % 3;
		else if (k == NAV_DOWN) csel = (csel + 1) % 3;
		else if (k == NAV_BACK || k == NAV_QUIT) break;
		else if (csel == 0 && k == NAV_LEFT)  cycle_rip_dest(cfg, -1);
		else if (csel == 0 && k == NAV_RIGHT) cycle_rip_dest(cfg, +1);
		else if (csel == 0 && k == NAV_SELECT) choose_rip_dest(in, cfg);
		else if (csel == 1 && k == NAV_SELECT) { confirmed = 1; break; }
		else if (csel == 2 && k == NAV_SELECT) break;
	}

	if (!confirmed) {
		cd_drive_close(&drv);
		return;
	}

	chd_telemetry_t dt;
	tui_prog_ctx_t pctx = { 0, 1, id.resolved_title, fpga_banner };
	char out_chd[CUE_PATH_MAX];
	chd_convert_result_t r = chd_rip_disc(
		&drv, &disc, &cfg->opts, accel, &dt,
		tui_progress_cb, &pctx,
		out_chd, sizeof(out_chd), err, sizeof(err));
	uint32_t rec = drv.recovered_sectors;
	uint32_t gap = drv.blanked_gap_sectors;
	cd_drive_close(&drv);

	if (r == CONVERT_OK && cfg->rip_eject) {
		cd_drive_eject(cfg->rip_device);
	}

	term_clear();
	printf("\033[1;36m====================================================================\033[0m\n");
	if (r == CONVERT_OK) {
		printf("\033[1;32m  SuperDock Rip Complete & Verified!\033[0m\n");
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("  Saved : %s\n", out_chd);
		if (rec > 0 || gap > 0) {
			printf("  Notes : %u retried sector(s), %u boundary gap sector(s) blanked\n", rec, gap);
		}
		telemetry_print_report(stdout, id.resolved_title, &dt);
	} else if (r == CONVERT_SKIPPED_EXISTS) {
		printf("\033[1;33m  Skipped — CHD Already Exists\033[0m\n");
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("  Existing: %s\n", out_chd);
	} else {
		printf("\033[1;31m  SuperDock Rip Failed\033[0m\n");
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("  Error: %s\n", err);
	}
	printf("\n  Press A / Enter / B / Q to return to menu...\n");
	fflush(stdout);
	while (input_poll(in, 250) == NAV_NONE) {}
}

// ============================================================================
// Main TUI Entry Point
// ============================================================================

int tui_run(chd_app_config_t *cfg, accel_backend_t *accel) {
	input_ctx_t in;
	input_init(&in);

	char fpga_banner[96];
	if (accel->fpga_has_zstd || accel->fpga_has_sha1) {
		snprintf(fpga_banner, sizeof(fpga_banner), "Cyclone V FPGA v%u.%u (%u lanes%s)",
		         accel->fpga_ver_maj, accel->fpga_ver_min, accel->fpga_lanes,
		         accel->fpga_has_sha1 ? " + SHA-1" : "");
	} else if (accel->fpga_detected) {
		snprintf(fpga_banner, sizeof(fpga_banner), "FPGA CHDZ v%u.%u (ARM SW mode)",
		         accel->fpga_ver_maj, accel->fpga_ver_min);
	} else {
		snprintf(fpga_banner, sizeof(fpga_banner), "ARM Software Engine");
	}

	int sel = 0;
	const int num_items = 10;
	cue_list_t scan;
	memset(&scan, 0, sizeof(scan));
	int need_rescan = 1;

	printf("\033[?25l"); // hide cursor

	for (;;) {
		if (need_rescan) {
			cue_list_free(&scan);
			cue_scan_dir(cfg->target_dir, cfg->recursive, &scan);
			need_rescan = 0;
		}

		term_clear();
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("\033[1;36m  MiSTer FPGA CHD (cdzs) Utility — %s\033[0m\n", fpga_banner);
		printf("\033[1;36m====================================================================\033[0m\n");
		printf("  Controls: D-Pad / Arrows = Move   A / Enter = Toggle / Select   Q = Quit\n");
		printf("--------------------------------------------------------------------\n");

		char rip_dest_sum[64];
		format_rip_dest_summary(cfg, rip_dest_sum, sizeof(rip_dest_sum));

		char labels[10][96];
		snprintf(labels[0], sizeof(labels[0]), "Target Folder       : %.44s", cfg->target_dir);
		snprintf(labels[1], sizeof(labels[1]), "Recursive Subfolders: %s", cfg->recursive ? "ON" : "OFF");
		snprintf(labels[2], sizeof(labels[2]), "Audio Track Codec   : %s",
		         cfg->opts.audio_codec == AUDIO_CODEC_FLAC ? "FLAC (cdfl, smaller)" : "Zstd (cdzs, pure FPGA)");
		snprintf(labels[3], sizeof(labels[3]), "Hunk Size           : %u frames (%s)",
		         cfg->opts.frames_per_hunk,
		         cfg->opts.frames_per_hunk == 4 ? "9.8 KB, MiSTer fast-seek" : "19.6 KB, chdman std");
		snprintf(labels[4], sizeof(labels[4]), "Zstd Level (SW)     : %d", cfg->opts.zstd_level);
		snprintf(labels[5], sizeof(labels[5]), "Delete Originals    : %s",
		         cfg->opts.delete_originals ? "ON (ONLY after full libchdr verify!)" : "OFF (keep .bin/.cue/.iso)");
		snprintf(labels[6], sizeof(labels[6]), "Rip Destination     : %.44s", rip_dest_sum);
		snprintf(labels[7], sizeof(labels[7]), ">>> START CONVERSION (%zu .cue/.iso disc%s found) <<<",
		         scan.count, scan.count == 1 ? "" : "s");
		snprintf(labels[8], sizeof(labels[8]), ">>> RIP DISC FROM SUPERDOCK (%s) <<<", cfg->rip_device);
		snprintf(labels[9], sizeof(labels[9]), "Quit");

		for (int i = 0; i < num_items; i++) {
			const char *color = "";
			if (i == 5 && cfg->opts.delete_originals) color = "\033[1;31m";
			if (i == 7 && scan.count > 0)             color = "\033[1;32m";
			if (i == 8)                               color = "\033[1;36m";
			if (i == sel) printf("  \033[7m > %-62s \033[0m\n", labels[i]);
			else          printf("   %s  %-62s\033[0m\n", color, labels[i]);
		}
		printf("--------------------------------------------------------------------\n");
		fflush(stdout);

		nav_key_t k = input_poll(&in, 250);
		if (k == NAV_UP)        sel = (sel + num_items - 1) % num_items;
		else if (k == NAV_DOWN) sel = (sel + 1) % num_items;
		else if (k == NAV_QUIT) break;
		else if (k == NAV_LEFT || k == NAV_RIGHT || k == NAV_SELECT) {
			if (sel == 0 && k == NAV_SELECT) {
				browse_folder(&in, cfg->target_dir, sizeof(cfg->target_dir));
				need_rescan = 1;
			} else if (sel == 1) {
				cfg->recursive = !cfg->recursive;
				need_rescan = 1;
			} else if (sel == 2) {
				cfg->opts.audio_codec = (cfg->opts.audio_codec == AUDIO_CODEC_FLAC)
				                      ? AUDIO_CODEC_ZSTD : AUDIO_CODEC_FLAC;
			} else if (sel == 3) {
				cfg->opts.frames_per_hunk = (cfg->opts.frames_per_hunk == 8) ? 4 : 8;
			} else if (sel == 4) {
				if (k == NAV_LEFT) cfg->opts.zstd_level = (cfg->opts.zstd_level > 1) ? cfg->opts.zstd_level - 1 : 6;
				else               cfg->opts.zstd_level = (cfg->opts.zstd_level < 6) ? cfg->opts.zstd_level + 1 : 1;
				accel->zstd_level = cfg->opts.zstd_level;
			} else if (sel == 5) {
				cfg->opts.delete_originals = !cfg->opts.delete_originals;
			} else if (sel == 6) {
				if (k == NAV_LEFT)       cycle_rip_dest(cfg, -1);
				else if (k == NAV_RIGHT) cycle_rip_dest(cfg, +1);
				else                     choose_rip_dest(&in, cfg);
			} else if (sel == 8 && k == NAV_SELECT) {
				tui_rip_superdock(&in, cfg, accel, fpga_banner);
				need_rescan = 1;
			} else if (sel == 9 && k == NAV_SELECT) {
				break;
			} else if (sel == 7 && k == NAV_SELECT && scan.count > 0) {
				// Execute batch conversion!
				chd_telemetry_t batch_t;
				telemetry_reset(&batch_t);
				size_t ok_cnt = 0, skip_cnt = 0, fail_cnt = 0;
				char last_err[256] = {0};

				for (size_t i = 0; i < scan.count; i++) {
					cue_disc_t disc;
					char err[256] = {0};
					if (cue_parse(scan.paths[i], &disc, err, sizeof(err)) != 0) {
						fail_cnt++;
						snprintf(last_err, sizeof(last_err), "%s", err);
						continue;
					}
					chd_telemetry_t dt;
					tui_prog_ctx_t pctx = { i, scan.count, disc.disc_name, fpga_banner };
					char out_chd[CUE_PATH_MAX];
					chd_convert_result_t r = chd_convert_disc(
						&disc, &cfg->opts, accel, &dt,
						tui_progress_cb, &pctx,
						out_chd, sizeof(out_chd), err, sizeof(err));
					if (r == CONVERT_OK) {
						ok_cnt++;
						telemetry_add(&batch_t, &dt);
					} else if (r == CONVERT_SKIPPED_EXISTS) {
						skip_cnt++;
					} else {
						fail_cnt++;
						snprintf(last_err, sizeof(last_err), "%s: %s", disc.disc_name, err);
					}
				}
				batch_t.end_ns = telemetry_now_ns();

				// Summary screen
				term_clear();
				printf("\033[1;36m====================================================================\033[0m\n");
				printf("\033[1;32m  Batch Complete!  Converted: %zu  Skipped: %zu  Failed: %zu\033[0m\n",
				       ok_cnt, skip_cnt, fail_cnt);
				printf("\033[1;36m====================================================================\033[0m\n");
				if (ok_cnt > 0) {
					telemetry_print_report(stdout, "Batch Total", &batch_t);
				}
				if (fail_cnt > 0) {
					printf("  \033[1;31mLast Error: %s\033[0m\n", last_err);
				}
				printf("\n  Press A / Enter / B / Q to return to menu...\n");
				fflush(stdout);
				while (input_poll(&in, 250) == NAV_NONE) {}
				need_rescan = 1;
			}
		}
	}

	printf("\033[?25h"); // restore cursor
	term_clear();
	cue_list_free(&scan);
	input_close(&in);
	return 0;
}
