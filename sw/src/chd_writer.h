#ifndef CHD_ACCEL_WRITER_H
#define CHD_ACCEL_WRITER_H

#include <stddef.h>
#include <stdint.h>

#include "accel_backend.h"
#include "cd_ripper.h"
#include "cue_parser.h"
#include "telemetry.h"

typedef enum {
	AUDIO_CODEC_FLAC = 0, // cdfl (ARM FLAC) for AUDIO tracks + cdzs (Zstd) for data tracks
	AUDIO_CODEC_ZSTD = 1  // cdzs (Zstd) for all tracks
} chd_audio_codec_t;

typedef void (*chd_progress_cb)(const char *phase, uint32_t done_hunks, uint32_t total_hunks,
                                const chd_telemetry_t *telem, void *userdata);
typedef int  (*chd_cancel_cb)(void *userdata);

typedef struct {
	chd_audio_codec_t audio_codec;
	uint32_t          frames_per_hunk; // 8 (standard 19584 B) or 4 (MiSTer fast-seek 9792 B)
	int               high_comp;       // 1 = High (FPGA Huff+Lazy / SW L6), 0 = Fast (L3)
	int               zstd_level;      // 1..9 (default 6 in High, 3 in Fast)
	int               verify_after;        // 1 = full libchdr read-back + SHA-1 check (required for safe delete)
	int               delete_originals;    // 1 = delete .cue + exclusively-referenced .bin files on verified success
	int               delete_if_chd_exists;// 1 = when output .chd already exists, verify it and delete originals if valid
	int               overwrite;           // 0 = skip if output .chd already exists
	chd_cancel_cb     cancel_cb;           // optional: returns non-zero to cancel running job & delete .tmp
	void             *cancel_userdata;
} chd_convert_opts_t;

typedef enum {
	CONVERT_OK = 0,
	CONVERT_SKIPPED_EXISTS = 1,
	CONVERT_SKIPPED_DELETED = 2, // Existing .chd verified valid; originals safely deleted
	CONVERT_CANCELLED = 3,       // Cancelled by user / Core OSD / signal; temp files cleaned up
	CONVERT_ERROR = -1
} chd_convert_result_t;

// Convert one parsed CUE/ISO disc into a CHD v5 file (atomic .chd.tmp -> verify -> rename -> optional delete).
chd_convert_result_t chd_convert_disc(const cue_disc_t *disc,
                                      const chd_convert_opts_t *opts,
                                      accel_backend_t *accel,
                                      chd_telemetry_t *telem_out,
                                      chd_progress_cb progress_cb,
                                      void *progress_userdata,
                                      char *out_chd_path, size_t out_chd_path_sz,
                                      char *errbuf, size_t errlen);

// Stream-rip a physical CD-ROM from `drv` directly through the FPGA/ARM CHD v5 pipeline
// into `disc->base_dir/disc->disc_name.chd` (creating parent dirs as needed, zero intermediate .bin).
chd_convert_result_t chd_rip_disc(cd_drive_t *drv,
                                  const cue_disc_t *disc,
                                  const chd_convert_opts_t *opts,
                                  accel_backend_t *accel,
                                  chd_telemetry_t *telem_out,
                                  chd_progress_cb progress_cb,
                                  void *progress_userdata,
                                  char *out_chd_path, size_t out_chd_path_sz,
                                  char *errbuf, size_t errlen);

#endif
