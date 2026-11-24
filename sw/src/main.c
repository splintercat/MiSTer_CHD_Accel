#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "accel_backend.h"
#include "chd_writer.h"
#include "cue_parser.h"
#include "telemetry.h"
#include "tui.h"

static void usage(const char *prog) {
	printf(
		"Usage: %s [options] [target_folder_or_cue]\n"
		"\n"
		"Modes:\n"
		"  (default)              Launch interactive HDMI/Console TUI (keyboard + gamepad)\n"
		"  --cli <path>           Non-interactive CLI conversion of folder or .cue file\n"
		"\n"
		"Options:\n"
		"  -r, --recursive        Recursively scan subdirectories for .cue files\n"
		"  --audio flac|zstd      Audio track codec: flac (cdfl, default) or zstd (cdzs)\n"
		"  --hunk-frames 8|4      Frames per hunk: 8 (19584 B, default) or 4 (9792 B)\n"
		"  --level <1..9>         Zstd compression level for SW backend (default: 3)\n"
		"  --delete               Delete original .bin/.cue ONLY after verified CHD creation\n"
		"  --overwrite            Overwrite existing .chd files (default: skip existing)\n"
		"  --no-verify            Skip libchdr read-back verification (ignored if --delete)\n"
		"  --sw                   Force ARM/Host software engine (skip FPGA offload)\n"
		"  -h, --help             Show this help\n",
		prog);
}

static void cli_progress_cb(const char *phase, uint32_t done, uint32_t total,
                            const chd_telemetry_t *t, void *userdata) {
	(void)userdata;
	double pct = (total > 0) ? (100.0 * (double)done / (double)total) : 0.0;
	char line[160];
	telemetry_format_line(t, line, sizeof(line));
	printf("\r  [%-10s] %5.1f%% (%u/%u) | %s   ", phase, pct, done, total, line);
	fflush(stdout);
}

int main(int argc, char **argv) {
	chd_app_config_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.recursive              = 1;
	cfg.opts.audio_codec       = AUDIO_CODEC_FLAC;
	cfg.opts.frames_per_hunk   = 8;
	cfg.opts.zstd_level        = 3;
	cfg.opts.verify_after      = 1;
	cfg.opts.delete_originals  = 0;
	cfg.opts.overwrite         = 0;

	// Default target directory on MiSTer / SuperStation One
	struct stat st;
	if (stat("/media/fat/games", &st) == 0 && S_ISDIR(st.st_mode)) {
		snprintf(cfg.target_dir, sizeof(cfg.target_dir), "/media/fat/games");
	} else if (stat("/media/fat", &st) == 0 && S_ISDIR(st.st_mode)) {
		snprintf(cfg.target_dir, sizeof(cfg.target_dir), "/media/fat");
	} else {
		snprintf(cfg.target_dir, sizeof(cfg.target_dir), ".");
	}

	int cli_mode = 0;
	int force_sw = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else if (strcmp(argv[i], "--cli") == 0) {
			cli_mode = 1;
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				snprintf(cfg.target_dir, sizeof(cfg.target_dir), "%s", argv[++i]);
			}
		} else if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--recursive") == 0) {
			cfg.recursive = 1;
		} else if (strcmp(argv[i], "--no-recursive") == 0) {
			cfg.recursive = 0;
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
			cfg.opts.zstd_level = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--delete") == 0) {
			cfg.opts.delete_originals = 1;
		} else if (strcmp(argv[i], "--overwrite") == 0) {
			cfg.opts.overwrite = 1;
		} else if (strcmp(argv[i], "--no-verify") == 0) {
			cfg.opts.verify_after = 0;
		} else if (strcmp(argv[i], "--sw") == 0) {
			force_sw = 1;
		} else if (argv[i][0] != '-') {
			snprintf(cfg.target_dir, sizeof(cfg.target_dir), "%s", argv[i]);
		} else {
			fprintf(stderr, "Unknown option: %s\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}

	accel_backend_t accel;
	if (accel_init_ex(&accel, cfg.opts.zstd_level, force_sw) != 0) {
		fprintf(stderr, "ERROR: Failed to initialize accelerator backend\n");
		return 1;
	}

	if (!cli_mode) {
		int rc = tui_run(&cfg, &accel);
		accel_free(&accel);
		return rc;
	}

	// Non-interactive CLI mode
	printf("============================================================\n");
	printf("  MiSTer CHD (cdzs) Converter — CLI Mode\n");
	printf("  Target    : %s (recursive=%s)\n", cfg.target_dir, cfg.recursive ? "yes" : "no");
	printf("  Codecs    : cdzs%s | hunk=%u frames | zstd_lvl=%d\n",
	       cfg.opts.audio_codec == AUDIO_CODEC_FLAC ? ",cdfl" : " (all tracks)",
	       cfg.opts.frames_per_hunk, cfg.opts.zstd_level);
	printf("  Safety    : verify=%s | delete_originals=%s\n",
	       (cfg.opts.verify_after || cfg.opts.delete_originals) ? "ON" : "OFF",
	       cfg.opts.delete_originals ? "ON" : "OFF");
	if (accel.fpga_has_zstd || accel.fpga_has_sha1) {
		printf("  Hardware  : Cyclone V FPGA v%u.%u (%u Zstd lanes%s)\n",
		       accel.fpga_ver_maj, accel.fpga_ver_min, accel.fpga_lanes,
		       accel.fpga_has_sha1 ? " + HW SHA-1/CRC16" : "");
	} else if (accel.fpga_detected) {
		printf("  Hardware  : FPGA CHDZ v%u.%u (%s -> ARM SW engine)\n",
		       accel.fpga_ver_maj, accel.fpga_ver_min,
		       force_sw ? "--sw forced" : "no Zstd lanes");
	} else {
		printf("  Hardware  : ARM/Host Software Engine\n");
	}
	printf("============================================================\n");

	cue_list_t list;
	if (cue_scan_dir(cfg.target_dir, cfg.recursive, &list) != 0) {
		fprintf(stderr, "ERROR: Failed to scan '%s'\n", cfg.target_dir);
		accel_free(&accel);
		return 1;
	}

	printf("Found %zu .cue file(s).\n\n", list.count);
	chd_telemetry_t batch_t;
	telemetry_reset(&batch_t);

	size_t ok_cnt = 0, skip_cnt = 0, fail_cnt = 0;
	for (size_t i = 0; i < list.count; i++) {
		printf("[%zu/%zu] %s\n", i + 1, list.count, list.paths[i]);
		cue_disc_t disc;
		char err[256] = {0};
		if (cue_parse(list.paths[i], &disc, err, sizeof(err)) != 0) {
			fprintf(stderr, "  [FAIL] CUE parse error: %s\n\n", err);
			fail_cnt++;
			continue;
		}
		printf("  Tracks: %d | Frames: %u (%.2f MiB raw)\n",
		       disc.num_tracks, disc.total_frames,
		       (double)((uint64_t)disc.total_frames * 2448ULL) / (1024.0 * 1024.0));

		chd_telemetry_t dt;
		char out_chd[CUE_PATH_MAX];
		chd_convert_result_t r = chd_convert_disc(
			&disc, &cfg.opts, &accel, &dt,
			cli_progress_cb, NULL,
			out_chd, sizeof(out_chd), err, sizeof(err));
		printf("\n");

		if (r == CONVERT_OK) {
			ok_cnt++;
			telemetry_add(&batch_t, &dt);
			printf("  [OK] Created: %s%s\n", out_chd,
			       cfg.opts.delete_originals ? " (originals verified & deleted)" : "");
			telemetry_print_report(stdout, disc.disc_name, &dt);
		} else if (r == CONVERT_SKIPPED_EXISTS) {
			skip_cnt++;
			printf("  [SKIP] Already exists: %s\n\n", out_chd);
		} else {
			fail_cnt++;
			fprintf(stderr, "  [FAIL] %s\n\n", err);
		}
	}

	batch_t.end_ns = telemetry_now_ns();
	printf("============================================================\n");
	printf("  Summary: converted=%zu  skipped=%zu  failed=%zu\n", ok_cnt, skip_cnt, fail_cnt);
	if (ok_cnt > 1) {
		telemetry_print_report(stdout, "Batch Overall", &batch_t);
	}
	printf("============================================================\n");

	cue_list_free(&list);
	accel_free(&accel);
	return (fail_cnt == 0) ? 0 : 1;
}
