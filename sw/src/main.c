#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "accel_backend.h"
#include "cd_ripper.h"
#include "chd_extract.h"
#include "chd_writer.h"
#include "cue_parser.h"
#include "disc_id.h"
#include "fpga_fb.h"
#include "telemetry.h"
#include "tui.h"

static volatile sig_atomic_t s_cli_cancel = 0;

static void cli_sig_handler(int sig) {
	(void)sig;
	s_cli_cancel = 1;
}

static void print_version(void) {
	printf(
		"mister-chd-accel v1.9 (MiSTer FPGA Hardware-Accelerated CHD Utility)\n"
		"License: GNU General Public License v3.0 (GPL-3.0)\n"
		"This program comes with ABSOLUTELY NO WARRANTY; for details see LICENSE.\n"
		"This is free software, and you are welcome to redistribute it under\n"
		"certain conditions (see LICENSE and THIRD_PARTY_LICENSES.txt).\n"
		"\n"
		"Third-Party Components:\n"
		"  - MiSTer FPGA sys/ framework (Alexey Melnikov, Till Harbaum — GPL-3.0/GPL-2.0+)\n"
		"  - Zstandard / libzstd (Meta Platforms, Inc. — BSD-3-Clause / GPL-2.0)\n"
		"  - libchdr (Romain Tisserand — BSD-3-Clause; miniz/dr_flac/LZMA — Public Domain/MIT)\n"
		"  - libFLAC (Josh Coalson, Xiph.Org Foundation — BSD-3-Clause)\n"
		"  - Metadata lookups: Libretro Redump DATs, MusicBrainz, GnuDB\n");
}

static void usage(const char *prog) {
	printf(
		"Usage: %s [options] [target_folder_or_disc]\n"
		"\n"
		"Modes:\n"
		"  (default)              Launch interactive HDMI/Console TUI (Neutral Home page)\n"
		"  --ui-home              Launch TUI on Neutral Home page (Ripper + Converter + Extractor)\n"
		"  --ui-convert           Launch TUI directly on CUE/BIN/ISO Batch Converter page\n"
		"  --ui-rip               Launch TUI directly on SuperDock Optical Ripper page\n"
		"  --ui-extract           Launch TUI directly on CHD Extractor (.chd -> .cue/.iso) page\n"
		"  --core-daemon          Core-watcher mode (auto-exits on core switch or script lock)\n"
		"  --cli <path>           Non-interactive CLI conversion of folder, .cue, or .iso -> .chd\n"
		"  --extract <path>       Non-interactive CLI extraction of folder or .chd -> .cue/.bin/.iso\n"
		"  --rip                  Rip physical CD-ROM from SuperDock directly to .chd\n"
		"  --rip-info             Identify inserted SuperDock disc & destination without ripping\n"
		"\n"
		"Conversion Options:\n"
		"  -r, --recursive        Recursively scan subdirectories (default)\n"
		"  --no-recursive         Scan only the target directory\n"
		"  --high                 High: FPGA Custom FSE + Lazy2 + Huffman / SW L6 (default)\n"
		"  --fast                 Fast: FPGA Fast / ARM SW Zstd L3\n"
		"  --ultra, --sdram-chains Ultra: FPGA 64K x 16-deep SDRAM chains (reloads SDRAM core)\n"
		"  --hybrid               Hybrid: FPGA SHA-1/CRC16/FLAC LPC-12 + Dual-Core ARM Zstd\n"
		"  --archival             Archival preset: Hybrid mode at ARM Zstd level 12\n"
		"  --max                  Max preset: Hybrid mode at ARM Zstd level 19\n"
		"  --compression <mode>   high | fast | ultra | hybrid | archival | max (default: high)\n"
		"  --level <1..19>        Zstd level 1..19 (auto-switches compression mode to Hybrid)\n"
		"  --audio flac|zstd      Audio track codec: flac (cdfl, HW LPC-12 default) or zstd\n"
		"  --hunk-frames 8|4      Frames per hunk: 8 (19584 B, default) or 4 (9792 B)\n"
		"  --delete               Delete original .bin/.cue/.iso ONLY after verified CHD creation\n"
		"  --delete-existing      If .chd already exists, verify it and delete original .bin/.cue/.iso\n"
		"  --overwrite            Overwrite existing output files (default: skip existing)\n"
		"  --no-verify            Skip libchdr read-back verification (ignored if --delete)\n"
		"  --sw                   Force ARM/Host software engine (skip FPGA offload)\n"
		"\n"
		"Extraction Options (--extract):\n"
		"  --extract-format <fmt> Output layout: bin (single .bin+.cue, default), split (Redump\n"
		"                         per-track .bin+.cue), or iso (2048B .iso; auto-fallback on audio)\n"
		"  --delete-chd           Delete source .chd ONLY after full rawsha1 verification passes\n"
		"\n"
		"SuperDock Rip Options:\n"
		"  --device <dev>         Optical drive device (default: /dev/sr0)\n"
		"  --drive <drv>          Rip to specific drive root + auto <System> folder\n"
		"                         (e.g. usb0..usb5, fat/sd, cifs, network, or /media/usb0)\n"
		"  --dest <dir>           Rip to an explicit base folder (skips auto <System> folder)\n"
		"                         (default without --drive/--dest: MiSTer priority order:\n"
		"                          /media/usb0..5 -> /media/network -> /media/fat/cifs -> /media/fat)\n"
		"  --name <title>         Override game title (skips online Redump lookup)\n"
		"  --offline              Skip online Redump lookup (use local cache / disc header only)\n"
		"  --eject                Eject disc tray after verified rip completes\n"
		"\n"
		"Launcher Options (chd_converter.sh):\n"
		"  --restore-menu         Restore MiSTer menu.rbf on exit (default in --cli / --rip)\n"
		"  --keep-core            Keep chd_accel.rbf loaded after exit\n"
		"  -V, --version          Show version, GPL-3.0 notice, and third-party attributions\n"
		"  -h, --help             Show this help\n",
		prog);
}

typedef struct {
	accel_backend_t *accel;
	const char      *mode_title;
	size_t           disc_idx;
	size_t           disc_total;
	const char      *disc_name;
	const char      *subtitle;
	uint64_t         last_osd_poll_ns;
	int              cancelled;
} cli_prog_ctx_t;

static int cli_cancel_cb(void *userdata) {
	cli_prog_ctx_t *p = (cli_prog_ctx_t *)userdata;
	if (s_cli_cancel) {
		if (p) p->cancelled = 1;
		return 1;
	}
	if (!p) return 0;
	if (p->cancelled) return 1;
	if (p->accel && p->accel->fpga_has_video) {
		uint64_t now = telemetry_now_ns();
		if (now - p->last_osd_poll_ns >= 100000000ULL) {
			p->last_osd_poll_ns = now;
			uint32_t osd = 0;
			uint16_t jlive = 0, jedge = 0;
			uint8_t trigs = 0;
			if (accel_read_osd_pad(p->accel, &osd, &trigs, &jlive, &jedge) == 0) {
				if (trigs & ACCEL_OSD_TRIG_CANCEL) {
					p->cancelled = 1;
					return 1;
				}
			}
		}
	}
	return 0;
}

static void cli_drain_osd_triggers(accel_backend_t *accel) {
	if (accel && accel->fpga_has_video && accel_fpga_alive(accel)) {
		uint32_t osd = 0;
		uint16_t jlive = 0, jedge = 0;
		uint8_t trigs = 0;
		(void)accel_read_osd_pad(accel, &osd, &trigs, &jlive, &jedge);
	}
}

static void cli_progress_cb(const char *phase, uint32_t done, uint32_t total,
                            const chd_telemetry_t *t, void *userdata) {
	cli_prog_ctx_t *p = (cli_prog_ctx_t *)userdata;
	double pct = (total > 0) ? (100.0 * (double)done / (double)total) : 0.0;
	char line[160];
	telemetry_format_line(t, line, sizeof(line));
	printf("\r  [%-10s] %5.1f%% (%u/%u) | %s   ", phase, pct, done, total, line);
	fflush(stdout);

	if (p && p->accel && p->accel->fpga_has_video) {
		fpga_fb_show_cli_progress(p->accel, p->mode_title, p->disc_idx, p->disc_total,
		                          p->disc_name, p->subtitle, phase, done, total, t);
	}
}

static void find_lookup_script(const char *argv0, char *out, size_t out_sz) {
	struct stat st;
	const char *mister_default = "/media/fat/Scripts/.chd_accel/chd_lookup.py";
	if (stat(mister_default, &st) == 0 && S_ISREG(st.st_mode)) {
		snprintf(out, out_sz, "%s", mister_default);
		return;
	}
	// Try sibling of executable or ../scripts/chd_lookup.py (host dev builds)
	const char *sl = strrchr(argv0, '/');
	if (sl) {
		size_t dlen = (size_t)(sl - argv0);
		if (dlen > 0 && dlen < 700) {
			char cand[CUE_PATH_MAX];
			snprintf(cand, sizeof(cand), "%.*s/chd_lookup.py", (int)dlen, argv0);
			if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
				snprintf(out, out_sz, "%s", cand);
				return;
			}
			snprintf(cand, sizeof(cand), "%.*s/../scripts/chd_lookup.py", (int)dlen, argv0);
			if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
				snprintf(out, out_sz, "%s", cand);
				return;
			}
		}
	}
	out[0] = '\0';
}

static void print_hw_banner(const accel_backend_t *accel, const chd_app_config_t *cfg) {
	if (accel && accel->hybrid_mode && (accel->fpga_has_sha1 || accel->fpga_has_flac)) {
		printf("  Hardware  : Hybrid — Cyclone V FPGA v%u.%u (%s%s) + Dual-Core ARM Zstd L%d\n",
		       accel->fpga_ver_maj, accel->fpga_ver_min,
		       accel->fpga_has_sha1 ? "HW SHA-1/CRC16" : "",
		       accel->fpga_has_flac ? (accel->fpga_ver_min >= 9 ? " + HW FLAC LPC-12" : " + HW FLAC") : "",
		       cfg->opts.zstd_level);
	} else if (accel && (accel->fpga_has_zstd || accel->fpga_has_sha1 || accel->fpga_has_flac)) {
		printf("  Hardware  : Cyclone V FPGA v%u.%u (%u Zstd lanes%s%s%s%s%s)\n",
		       accel->fpga_ver_maj, accel->fpga_ver_min, accel->fpga_lanes,
		       accel->fpga_has_flac ? (accel->fpga_ver_min >= 9 ? " + HW FLAC LPC-12" : " + HW FLAC") : "",
		       accel->fpga_has_sha1 ? " + HW SHA-1/CRC16" : "",
		       accel->fpga_has_fused ? " + Fused" : "",
		       accel->fpga_has_high_comp ? " + HighComp" : "",
		       accel->fpga_has_sdram_chains ? " + SDRAM-64K" : "");
	} else if (accel && accel->fpga_detected) {
		printf("  Hardware  : FPGA CHDZ v%u.%u (%s -> ARM SW engine L%d)\n",
		       accel->fpga_ver_maj, accel->fpga_ver_min,
		       cfg->force_sw ? "--sw forced" : "no Zstd lanes",
		       cfg->opts.zstd_level);
	} else {
		printf("  Hardware  : ARM/Host Software Engine (Zstd L%d)\n", cfg->opts.zstd_level);
	}
}

static int run_rip_cli(const chd_app_config_t *cfg, accel_backend_t *accel,
                       const char *name_override, int info_only, int force_sw) {
	(void)force_sw;
	printf("============================================================\n");
	printf("  MiSTer SuperDock Optical Ripper — %s\n", info_only ? "Disc Identify" : "Direct-to-CHD");
	printf("  Device    : %s\n", cfg->rip_device);
	if (!info_only) {
		printf("  Codecs    : cdzs%s | comp=%s | hunk=%u frames | zstd_lvl=%d\n",
		       cfg->opts.audio_codec == AUDIO_CODEC_FLAC ? ",cdfl" : " (all tracks)",
		       chd_comp_mode_short(cfg->opts.comp_mode),
		       cfg->opts.frames_per_hunk, cfg->opts.zstd_level);
		printf("  Safety    : verify=%s | eject=%s\n",
		       cfg->opts.verify_after ? "ON" : "OFF",
		       cfg->rip_eject ? "ON" : "OFF");
		print_hw_banner(accel, cfg);
	}
	printf("============================================================\n");

	cd_drive_t drv;
	char err[256] = {0};
	if (cd_drive_open(&drv, cfg->rip_device, err, sizeof(err)) != 0) {
		fprintf(stderr, "ERROR: %s\n", err);
		return 1;
	}

	disc_identity_t id;
	disc_identify(&drv, &id);
	if (name_override && name_override[0]) {
		snprintf(id.resolved_title, sizeof(id.resolved_title), "%s", name_override);
		snprintf(id.lookup_source, sizeof(id.lookup_source), "User Override");
		disc_sanitize_names(&id);
	} else {
		disc_resolve_title(&id, cfg->lookup_script, !cfg->rip_offline);
	}

	// Build destination game subfolder using selected mode:
	//   - RIP_DEST_MISTER_AUTO: MiSTer priority (/media/usb0..5 -> network -> fat/cifs -> fat)
	//   - RIP_DEST_DRIVE:       Selected drive root + auto-detected <System>
	//   - RIP_DEST_EXPLICIT:    Exact user folder (no <System> appended)
	char out_dir[CUE_PATH_MAX];
	char mode_desc[192];
	disc_resolve_rip_dir(&id, cfg->rip_dest_mode, cfg->rip_drive_root, cfg->rip_dest,
	                     out_dir, sizeof(out_dir), mode_desc, sizeof(mode_desc));

	cue_disc_t disc;
	cd_drive_to_cue_disc(&drv, out_dir, id.resolved_title, &disc);

	printf("  System      : %s (MiSTer folder: %s)\n", id.system_name, id.mister_folder);
	printf("  Serial      : %s\n", id.serial[0] ? id.serial : "(none)");
	if (id.volume_id[0]) {
		printf("  Volume ID   : %s\n", id.volume_id);
	}
	printf("  Game Title  : %s  [%s]\n", id.resolved_title, id.lookup_source);
	printf("  Dest Mode   : %s\n", mode_desc);
	printf("  Subfolder   : %s\n", out_dir);
	printf("  Output CHD  : %s/%s.chd\n", out_dir, id.resolved_title);
	printf("  Disc Layout : %d track(s) | %u frames (%.2f MiB raw)\n",
	       disc.num_tracks, disc.total_frames,
	       (double)((uint64_t)disc.total_frames * 2448ULL) / (1024.0 * 1024.0));
	for (int i = 0; i < disc.num_tracks; i++) {
		const cue_track_t *tr = &disc.tracks[i];
		printf("    Track %02d : %-9s | start LBA %6u | %6u frames (pregap %u)\n",
		       tr->track_num, cue_track_type_str(tr->type),
		       drv.track_start_lba[i], tr->frames, tr->pregap_frames);
	}
	printf("------------------------------------------------------------\n");

	if (info_only) {
		cd_drive_close(&drv);
		return 0;
	}

	chd_telemetry_t dt;
	char out_chd[CUE_PATH_MAX];
	char sub_info[320];
	snprintf(sub_info, sizeof(sub_info), "%s | %s | %s",
	         id.system_name, id.serial[0] ? id.serial : "No Serial", mode_desc);
	cli_prog_ctx_t pctx;
	memset(&pctx, 0, sizeof(pctx));
	pctx.accel      = accel;
	pctx.mode_title = "SuperDock Optical Rip";
	pctx.disc_idx   = 0;
	pctx.disc_total = 1;
	pctx.disc_name  = id.resolved_title;
	pctx.subtitle   = sub_info;

	s_cli_cancel = 0;
	signal(SIGINT,  cli_sig_handler);
	signal(SIGTERM, cli_sig_handler);
	cli_drain_osd_triggers(accel);

	chd_convert_opts_t opts_run = cfg->opts;
	opts_run.cancel_cb       = cli_cancel_cb;
	opts_run.cancel_userdata = &pctx;

	chd_convert_result_t r = chd_rip_disc(
		&drv, &disc, &opts_run, accel, &dt,
		cli_progress_cb, &pctx,
		out_chd, sizeof(out_chd), err, sizeof(err));
	printf("\n");

	uint32_t rec = drv.recovered_sectors;
	uint32_t gap = drv.blanked_gap_sectors;
	cd_drive_close(&drv);

	if (r == CONVERT_OK) {
		fpga_fb_show_cli_done(accel, "SuperDock Optical Rip", id.resolved_title, out_chd, &dt, 1, NULL);
		printf("  [OK] Ripped & Verified: %s\n", out_chd);
		if (rec > 0 || gap > 0) {
			printf("  [INFO] Optical notes: %u retried sector(s), %u boundary gap sector(s) blanked\n",
			       rec, gap);
		}
		telemetry_print_report(stdout, id.resolved_title, &dt);
		if (cfg->rip_eject) {
			printf("  [INFO] Ejecting disc from %s...\n", cfg->rip_device);
			if (cd_drive_eject(cfg->rip_device) != 0) {
				fprintf(stderr, "  [WARN] Could not eject %s (tray may be busy or manual)\n", cfg->rip_device);
			}
		}
		return 0;
	} else if (r == CONVERT_CANCELLED) {
		fpga_fb_show_cli_done(accel, "SuperDock Optical Rip", id.resolved_title, out_chd, &dt, 0,
		                      "Cancelled by user (temporary files cleaned up)");
		printf("  [CANCELLED] Rip cancelled — temporary files cleaned up.\n");
		return 130;
	} else if (r == CONVERT_SKIPPED_EXISTS) {
		printf("  [SKIP] Already exists: %s (pass --overwrite to re-rip)\n", out_chd);
		return 0;
	} else {
		fpga_fb_show_cli_done(accel, "SuperDock Optical Rip", id.resolved_title, out_chd, &dt, 0, err);
		fprintf(stderr, "  [FAIL] %s\n", err);
		return 1;
	}
}

static int run_extract_cli(const chd_app_config_t *cfg, accel_backend_t *accel) {
	printf("============================================================\n");
	printf("  MiSTer CHD Extractor (.chd -> .cue/.bin/.iso) — CLI Mode\n");
	printf("  Target    : %s (recursive=%s)\n", cfg->extract_dir, cfg->extract_recursive ? "yes" : "no");
	printf("  Format    : %s | overwrite=%s | delete_chd=%s\n",
	       chd_extract_fmt_name(cfg->extract_opts.format),
	       cfg->extract_opts.overwrite ? "ON" : "OFF",
	       cfg->extract_opts.delete_chd ? "ON (after rawsha1 verify)" : "OFF");
	if (accel && accel->fpga_has_sha1) {
		printf("  Hardware  : Cyclone V FPGA v%u.%u (HW SHA-1/CRC16 + Dual-Core NEON)\n",
		       accel->fpga_ver_maj, accel->fpga_ver_min);
	} else if (accel && accel->fpga_detected) {
		printf("  Hardware  : FPGA CHDZ v%u.%u (%s -> ARM Dual-Core NEON SW)\n",
		       accel->fpga_ver_maj, accel->fpga_ver_min,
		       cfg->force_sw ? "--sw forced" : "no HW SHA-1");
	} else {
		printf("  Hardware  : ARM/Host Dual-Core Software Engine\n");
	}
	printf("============================================================\n");

	cue_list_t list;
	if (chd_scan_dir(cfg->extract_dir, cfg->extract_recursive, &list) != 0) {
		fprintf(stderr, "ERROR: Failed to scan '%s'\n", cfg->extract_dir);
		return 1;
	}

	printf("Found %zu CHD archive(s).\n\n", list.count);
	chd_telemetry_t batch_t;
	telemetry_reset(&batch_t);

	s_cli_cancel = 0;
	signal(SIGINT,  cli_sig_handler);
	signal(SIGTERM, cli_sig_handler);
	cli_drain_osd_triggers(accel);

	size_t ok_cnt = 0, skip_cnt = 0, fail_cnt = 0;
	int cli_cancelled = 0;
	for (size_t i = 0; i < list.count; i++) {
		if (s_cli_cancel) {
			cli_cancelled = 1;
			break;
		}
		const char *sl = strrchr(list.paths[i], '/');
		const char *dname = sl ? (sl + 1) : list.paths[i];
		printf("[%zu/%zu] %s\n", i + 1, list.count, list.paths[i]);

		chd_telemetry_t dt;
		char out_primary[CUE_PATH_MAX] = {0};
		char err[256] = {0};
		chd_extract_fmt_t act_fmt = cfg->extract_opts.format;

		cli_prog_ctx_t pctx;
		memset(&pctx, 0, sizeof(pctx));
		pctx.accel      = accel;
		pctx.mode_title = "Batch CHD Extraction";
		pctx.disc_idx   = i;
		pctx.disc_total = list.count;
		pctx.disc_name  = dname;
		pctx.subtitle   = chd_extract_fmt_name(cfg->extract_opts.format);

		chd_extract_opts_t opts_run = cfg->extract_opts;
		opts_run.cancel_cb       = cli_cancel_cb;
		opts_run.cancel_userdata = &pctx;

		chd_extract_result_t r = chd_extract_disc(
			list.paths[i], &opts_run, accel, &dt,
			cli_progress_cb, &pctx,
			out_primary, sizeof(out_primary), &act_fmt,
			err, sizeof(err));
		printf("\n");

		if (r == EXTRACT_CANCELLED) {
			cli_cancelled = 1;
			fpga_fb_show_cli_done(accel, "Batch CHD Extraction", dname, out_primary, &dt, 0,
			                      "Cancelled by user (temporary files cleaned up)");
			printf("  [CANCELLED] Stopped on %s — temp files cleaned up, source .chd kept.\n\n", dname);
			break;
		} else if (r == EXTRACT_OK) {
			ok_cnt++;
			telemetry_add(&batch_t, &dt);
			fpga_fb_show_cli_done(accel, "Batch CHD Extraction", dname, out_primary, &dt, 1, NULL);
			if (cfg->extract_opts.format == EXTRACT_FMT_ISO && act_fmt != EXTRACT_FMT_ISO) {
				printf("  [INFO] Multi-track/audio disc -> auto-fallback to BIN+CUE\n");
			}
			printf("  [OK] Extracted & Verified: %s%s\n", out_primary,
			       cfg->extract_opts.delete_chd ? " (source .chd deleted)" : "");
			telemetry_print_report(stdout, dname, &dt);
		} else if (r == EXTRACT_SKIPPED_EXISTS) {
			skip_cnt++;
			printf("  [SKIP] Already exists: %s\n\n", out_primary);
		} else {
			fail_cnt++;
			fpga_fb_show_cli_done(accel, "Batch CHD Extraction", dname, out_primary, &dt, 0, err);
			fprintf(stderr, "  [FAIL] %s\n\n", err);
		}
	}

	batch_t.end_ns = telemetry_now_ns();
	printf("============================================================\n");
	if (cli_cancelled) {
		printf("  Summary (CANCELLED): extracted=%zu  skipped=%zu  failed=%zu\n",
		       ok_cnt, skip_cnt, fail_cnt);
	} else {
		printf("  Summary: extracted=%zu  skipped=%zu  failed=%zu\n",
		       ok_cnt, skip_cnt, fail_cnt);
	}
	if (ok_cnt > 1) {
		telemetry_print_report(stdout, "Extract Batch Overall", &batch_t);
	}
	printf("============================================================\n");

	cue_list_free(&list);
	if (cli_cancelled) return 130;
	return (fail_cnt == 0) ? 0 : 1;
}

int main(int argc, char **argv) {
	chd_app_config_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.recursive                  = 1;
	cfg.extract_recursive          = 1;
	cfg.opts.audio_codec           = AUDIO_CODEC_FLAC;
	cfg.opts.frames_per_hunk       = 8;
	chd_comp_mode_apply(&cfg.opts, COMP_MODE_HIGH); // Default: High (FPGA L6)
	cfg.opts.verify_after          = 1;
	cfg.opts.delete_originals      = 0;
	cfg.opts.delete_if_chd_exists  = 0;
	cfg.opts.overwrite             = 0;
	cfg.extract_opts.format        = EXTRACT_FMT_CUE_SINGLE;
	cfg.extract_opts.overwrite     = 0;
	cfg.extract_opts.delete_chd    = 0;
	snprintf(cfg.rip_device, sizeof(cfg.rip_device), "/dev/sr0");
	find_lookup_script(argv[0], cfg.lookup_script, sizeof(cfg.lookup_script));

	// Default target directory on MiSTer / SuperStation One (prefer SuperDock SSD)
	struct stat st;
	if (stat("/media/usb0/games", &st) == 0 && S_ISDIR(st.st_mode)) {
		snprintf(cfg.target_dir, sizeof(cfg.target_dir), "/media/usb0/games");
	} else if (stat("/media/fat/games", &st) == 0 && S_ISDIR(st.st_mode)) {
		snprintf(cfg.target_dir, sizeof(cfg.target_dir), "/media/fat/games");
	} else if (stat("/media/fat", &st) == 0 && S_ISDIR(st.st_mode)) {
		snprintf(cfg.target_dir, sizeof(cfg.target_dir), "/media/fat");
	} else {
		snprintf(cfg.target_dir, sizeof(cfg.target_dir), ".");
	}
	snprintf(cfg.extract_dir, sizeof(cfg.extract_dir), "%s", cfg.target_dir);

	int cli_mode        = 0;
	int extract_mode    = 0;
	int extract_dir_set = 0;
	int rip_mode        = 0;
	int rip_info        = 0;
	char name_override[256] = {0};

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--version") == 0 ||
		           strcmp(argv[i], "--license") == 0) {
			print_version();
			return 0;
		} else if (strcmp(argv[i], "--ui-home") == 0) {
			cfg.start_page = TUI_PAGE_HOME;
		} else if (strcmp(argv[i], "--ui-convert") == 0) {
			cfg.start_page = TUI_PAGE_CONVERT;
		} else if (strcmp(argv[i], "--ui-rip") == 0) {
			cfg.start_page = TUI_PAGE_RIP;
		} else if (strcmp(argv[i], "--ui-extract") == 0) {
			cfg.start_page = TUI_PAGE_EXTRACT;
		} else if (strcmp(argv[i], "--core-daemon") == 0) {
			cfg.core_daemon = 1;
		} else if (strcmp(argv[i], "--cli") == 0) {
			cli_mode = 1;
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				snprintf(cfg.target_dir, sizeof(cfg.target_dir), "%s", argv[++i]);
				if (!extract_dir_set) {
					snprintf(cfg.extract_dir, sizeof(cfg.extract_dir), "%s", cfg.target_dir);
				}
			}
		} else if (strcmp(argv[i], "--extract") == 0) {
			extract_mode = 1;
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				snprintf(cfg.extract_dir, sizeof(cfg.extract_dir), "%s", argv[++i]);
				extract_dir_set = 1;
			}
		} else if (strcmp(argv[i], "--extract-format") == 0 && i + 1 < argc) {
			i++;
			if (strcmp(argv[i], "split") == 0 || strcmp(argv[i], "redump") == 0) {
				cfg.extract_opts.format = EXTRACT_FMT_CUE_SPLIT;
			} else if (strcmp(argv[i], "iso") == 0) {
				cfg.extract_opts.format = EXTRACT_FMT_ISO;
			} else {
				cfg.extract_opts.format = EXTRACT_FMT_CUE_SINGLE;
			}
		} else if (strcmp(argv[i], "--delete-chd") == 0) {
			cfg.extract_opts.delete_chd = 1;
		} else if (strcmp(argv[i], "--rip") == 0) {
			rip_mode = 1;
		} else if (strcmp(argv[i], "--rip-info") == 0) {
			rip_mode = 1;
			rip_info = 1;
		} else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
			snprintf(cfg.rip_device, sizeof(cfg.rip_device), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--drive") == 0 && i + 1 < argc) {
			cfg.rip_dest_mode = RIP_DEST_DRIVE;
			disc_normalize_drive_arg(argv[++i], cfg.rip_drive_root, sizeof(cfg.rip_drive_root));
		} else if (strcmp(argv[i], "--dest") == 0 && i + 1 < argc) {
			cfg.rip_dest_mode = RIP_DEST_EXPLICIT;
			snprintf(cfg.rip_dest, sizeof(cfg.rip_dest), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
			snprintf(name_override, sizeof(name_override), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--offline") == 0) {
			cfg.rip_offline = 1;
		} else if (strcmp(argv[i], "--eject") == 0) {
			cfg.rip_eject = 1;
		} else if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--recursive") == 0) {
			cfg.recursive         = 1;
			cfg.extract_recursive = 1;
		} else if (strcmp(argv[i], "--no-recursive") == 0) {
			cfg.recursive         = 0;
			cfg.extract_recursive = 0;
		} else if (strcmp(argv[i], "--high") == 0) {
			chd_comp_mode_apply(&cfg.opts, COMP_MODE_HIGH);
		} else if (strcmp(argv[i], "--fast") == 0) {
			chd_comp_mode_apply(&cfg.opts, COMP_MODE_FAST);
		} else if (strcmp(argv[i], "--ultra") == 0 || strcmp(argv[i], "--sdram-chains") == 0) {
			chd_comp_mode_apply(&cfg.opts, COMP_MODE_ULTRA_SDRAM);
		} else if (strcmp(argv[i], "--hybrid") == 0) {
			chd_comp_mode_apply(&cfg.opts, COMP_MODE_HYBRID);
		} else if (strcmp(argv[i], "--archival") == 0) {
			chd_comp_mode_apply(&cfg.opts, COMP_MODE_ARCHIVAL);
		} else if (strcmp(argv[i], "--max") == 0) {
			chd_comp_mode_apply(&cfg.opts, COMP_MODE_MAX);
		} else if (strcmp(argv[i], "--compression") == 0 && i + 1 < argc) {
			i++;
			chd_comp_mode_t pm = COMP_MODE_HIGH;
			if (chd_comp_mode_parse(argv[i], &pm) != 0) {
				fprintf(stderr, "Unknown --compression mode: %s (expected high|fast|ultra|hybrid|archival|max)\n", argv[i]);
				return 2;
			}
			chd_comp_mode_apply(&cfg.opts, pm);
		} else if (strcmp(argv[i], "--audio") == 0 && i + 1 < argc) {
			i++;
			if (strcmp(argv[i], "zstd") == 0 || strcmp(argv[i], "cdzs") == 0) {
				cfg.opts.audio_codec = AUDIO_CODEC_ZSTD;
			} else {
				cfg.opts.audio_codec = AUDIO_CODEC_FLAC;
			}
		} else if (strcmp(argv[i], "--hunk-frames") == 0 && i + 1 < argc) {
			int hf = atoi(argv[++i]);
			cfg.opts.frames_per_hunk = (hf == 4) ? 4U : 8U;
		} else if (strcmp(argv[i], "--level") == 0 && i + 1 < argc) {
			int lvl = atoi(argv[++i]);
			chd_comp_level_apply(&cfg.opts, lvl); // Auto-switches mode to Hybrid!
		} else if (strcmp(argv[i], "--delete") == 0) {
			cfg.opts.delete_originals = 1;
		} else if (strcmp(argv[i], "--delete-existing") == 0) {
			cfg.opts.delete_if_chd_exists = 1;
		} else if (strcmp(argv[i], "--overwrite") == 0) {
			cfg.opts.overwrite         = 1;
			cfg.extract_opts.overwrite = 1;
		} else if (strcmp(argv[i], "--no-verify") == 0) {
			cfg.opts.verify_after = 0;
		} else if (strcmp(argv[i], "--sw") == 0) {
			cfg.force_sw = 1;
		} else if (argv[i][0] != '-') {
			snprintf(cfg.target_dir, sizeof(cfg.target_dir), "%s", argv[i]);
			snprintf(cfg.extract_dir, sizeof(cfg.extract_dir), "%s", argv[i]);
		} else {
			fprintf(stderr, "Unknown option: %s\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}

	// Fast path for --rip-info: no FPGA/accelerator init needed
	if (rip_mode && rip_info) {
		return run_rip_cli(&cfg, NULL, name_override, 1, cfg.force_sw);
	}

	accel_backend_t accel;
	if (accel_init_ex(&accel, cfg.opts.zstd_level, cfg.force_sw) != 0) {
		fprintf(stderr, "ERROR: Failed to initialize accelerator backend\n");
		return 1;
	}
	if (!cfg.force_sw && accel.fpga_detected && cfg.opts.comp_mode == COMP_MODE_ULTRA_SDRAM &&
	    !accel.fpga_has_sdram_chains) {
		char rmsg[192] = {0};
		if (accel_reload_bitstream(&accel, 1, rmsg, sizeof(rmsg)) != 0) {
			fprintf(stderr, "[WARN] Ultra SDRAM unavailable (%s) — falling back to High (FPGA L6)\n",
			        rmsg[0] ? rmsg : "SDRAM core not loaded");
			chd_comp_mode_apply(&cfg.opts, COMP_MODE_HIGH);
		}
	}
	accel.high_comp  = cfg.opts.high_comp;
	accel.zstd_level = cfg.opts.zstd_level;
	accel_set_modes(&accel, cfg.force_sw, chd_comp_mode_is_hybrid(cfg.opts.comp_mode));

	if (rip_mode) {
		int rc = run_rip_cli(&cfg, &accel, name_override, 0, cfg.force_sw);
		accel_free(&accel);
		return rc;
	}

	if (extract_mode) {
		int rc = run_extract_cli(&cfg, &accel);
		accel_free(&accel);
		return rc;
	}

	if (!cli_mode) {
		int rc = tui_run(&cfg, &accel);
		if (!cfg.core_daemon && accel_fpga_alive(&accel)) {
			accel_video_reset_splash(&accel);
		}
		accel_free(&accel);
		return rc;
	}

	// Non-interactive CLI mode
	printf("============================================================\n");
	printf("  MiSTer CHD (cdzs) Converter — CLI Mode\n");
	printf("  Target    : %s (recursive=%s)\n", cfg.target_dir, cfg.recursive ? "yes" : "no");
	printf("  Codecs    : cdzs%s | comp=%s | hunk=%u frames | zstd_lvl=%d\n",
	       cfg.opts.audio_codec == AUDIO_CODEC_FLAC ? ",cdfl" : " (all tracks)",
	       chd_comp_mode_short(cfg.opts.comp_mode),
	       cfg.opts.frames_per_hunk, cfg.opts.zstd_level);
	printf("  Safety    : verify=%s | delete_originals=%s | delete_existing=%s\n",
	       (cfg.opts.verify_after || cfg.opts.delete_originals) ? "ON" : "OFF",
	       cfg.opts.delete_originals ? "ON" : "OFF",
	       cfg.opts.delete_if_chd_exists ? "ON" : "OFF");
	print_hw_banner(&accel, &cfg);
	printf("============================================================\n");

	cue_list_t list;
	if (cue_scan_dir(cfg.target_dir, cfg.recursive, &list) != 0) {
		fprintf(stderr, "ERROR: Failed to scan '%s'\n", cfg.target_dir);
		accel_free(&accel);
		return 1;
	}

	printf("Found %zu disc image(s) (.cue/.iso).\n\n", list.count);
	chd_telemetry_t batch_t;
	telemetry_reset(&batch_t);

	s_cli_cancel = 0;
	signal(SIGINT,  cli_sig_handler);
	signal(SIGTERM, cli_sig_handler);
	cli_drain_osd_triggers(&accel);

	size_t ok_cnt = 0, skip_cnt = 0, clean_cnt = 0, fail_cnt = 0;
	int cli_cancelled = 0;
	for (size_t i = 0; i < list.count; i++) {
		if (s_cli_cancel) {
			cli_cancelled = 1;
			break;
		}
		printf("[%zu/%zu] %s\n", i + 1, list.count, list.paths[i]);
		cue_disc_t disc;
		char err[256] = {0};
		if (cue_parse(list.paths[i], &disc, err, sizeof(err)) != 0) {
			fprintf(stderr, "  [FAIL] CUE/ISO parse error: %s\n\n", err);
			fail_cnt++;
			continue;
		}
		printf("  Tracks: %d | Frames: %u (%.2f MiB raw)\n",
		       disc.num_tracks, disc.total_frames,
		       (double)((uint64_t)disc.total_frames * 2448ULL) / (1024.0 * 1024.0));

		chd_telemetry_t dt;
		char out_chd[CUE_PATH_MAX];
		cli_prog_ctx_t pctx;
		memset(&pctx, 0, sizeof(pctx));
		pctx.accel      = &accel;
		pctx.mode_title = "Batch CHD Conversion";
		pctx.disc_idx   = i;
		pctx.disc_total = list.count;
		pctx.disc_name  = disc.disc_name;
		pctx.subtitle   = disc.base_dir;

		chd_convert_opts_t opts_run = cfg.opts;
		opts_run.cancel_cb       = cli_cancel_cb;
		opts_run.cancel_userdata = &pctx;

		chd_convert_result_t r = chd_convert_disc(
			&disc, &opts_run, &accel, &dt,
			cli_progress_cb, &pctx,
			out_chd, sizeof(out_chd), err, sizeof(err));
		printf("\n");

		if (r == CONVERT_CANCELLED) {
			cli_cancelled = 1;
			fpga_fb_show_cli_done(&accel, "Batch CHD Conversion", disc.disc_name, out_chd, &dt, 0,
			                      "Cancelled by user (temporary files cleaned up)");
			printf("  [CANCELLED] Stopped on %s — temporary files cleaned up.\n\n", disc.disc_name);
			break;
		} else if (r == CONVERT_OK) {
			ok_cnt++;
			telemetry_add(&batch_t, &dt);
			fpga_fb_show_cli_done(&accel, "Batch CHD Conversion", disc.disc_name, out_chd, &dt, 1, NULL);
			printf("  [OK] Created: %s%s\n", out_chd,
			       cfg.opts.delete_originals ? " (originals verified & deleted)" : "");
			telemetry_print_report(stdout, disc.disc_name, &dt);
		} else if (r == CONVERT_SKIPPED_DELETED) {
			clean_cnt++;
			printf("  [CLEAN] Existing CHD verified valid -> originals deleted: %s (verify %.1fs)\n\n",
			       out_chd, (double)dt.verify_ns / 1e9);
		} else if (r == CONVERT_SKIPPED_EXISTS) {
			skip_cnt++;
			printf("  [SKIP] Already exists: %s\n\n", out_chd);
		} else {
			fail_cnt++;
			fpga_fb_show_cli_done(&accel, "Batch CHD Conversion", disc.disc_name, out_chd, &dt, 0, err);
			fprintf(stderr, "  [FAIL] %s\n\n", err);
		}
	}

	batch_t.end_ns = telemetry_now_ns();
	printf("============================================================\n");
	if (cli_cancelled) {
		printf("  Summary (CANCELLED): converted=%zu  cleaned=%zu  skipped=%zu  failed=%zu\n",
		       ok_cnt, clean_cnt, skip_cnt, fail_cnt);
	} else if (clean_cnt > 0) {
		printf("  Summary: converted=%zu  cleaned=%zu  skipped=%zu  failed=%zu\n",
		       ok_cnt, clean_cnt, skip_cnt, fail_cnt);
	} else {
		printf("  Summary: converted=%zu  skipped=%zu  failed=%zu\n", ok_cnt, skip_cnt, fail_cnt);
	}
	if (ok_cnt > 1) {
		telemetry_print_report(stdout, "Batch Overall", &batch_t);
	}
	printf("============================================================\n");

	cue_list_free(&list);
	accel_free(&accel);
	if (cli_cancelled) return 130;
	return (fail_cnt == 0) ? 0 : 1;
}
