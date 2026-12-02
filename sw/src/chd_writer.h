#ifndef CHD_ACCEL_WRITER_H
#define CHD_ACCEL_WRITER_H

#include <stddef.h>
#include <stdint.h>

#include "accel_backend.h"
#include "cd_ripper.h"
#include "cue_parser.h"
#include "telemetry.h"

typedef enum {
	AUDIO_CODEC_FLAC = 0, // cdfl (FPGA HW LPC-12 FLAC / ARM libFLAC) for AUDIO + cdzs for data
	AUDIO_CODEC_ZSTD = 1  // cdzs (Zstd) for all tracks
} chd_audio_codec_t;

typedef enum {
	COMP_MODE_HIGH        = 0, // FPGA High (L6, Custom FSE + Lazy2 + Huffman, no SDRAM)
	COMP_MODE_FAST        = 1, // FPGA Fast (L3, max speed, no SDRAM)
	COMP_MODE_ULTRA_SDRAM = 2, // FPGA Ultra SDRAM (64K x 16-deep chains, reloads chd_accel_sdram.rbf)
	COMP_MODE_HYBRID      = 3, // Hybrid: FPGA HW SHA-1/CRC16/FLAC LPC-12 + ARM libzstd (L1..L19)
	COMP_MODE_ARCHIVAL    = 4, // Hybrid Archival preset (ARM libzstd L12 + FPGA HW SHA-1/CRC16/FLAC)
	COMP_MODE_MAX         = 5, // Hybrid Max preset (ARM libzstd L19 + FPGA HW SHA-1/CRC16/FLAC)
	COMP_MODE_COUNT       = 6
} chd_comp_mode_t;

typedef void (*chd_progress_cb)(const char *phase, uint32_t done_hunks, uint32_t total_hunks,
                                const chd_telemetry_t *telem, void *userdata);
typedef int  (*chd_cancel_cb)(void *userdata);

typedef struct {
	chd_audio_codec_t audio_codec;
	uint32_t          frames_per_hunk; // 8 (standard 19584 B) or 4 (MiSTer fast-seek 9792 B)
	chd_comp_mode_t   comp_mode;       // Unified compression mode (auto-synced with zstd_level)
	int               high_comp;       // 1 = High/Ultra/Hybrid, 0 = Fast (derived from comp_mode)
	int               zstd_level;      // 1..19 (auto-updated by comp_mode; editing level -> Hybrid)
	int               verify_after;        // 1 = full libchdr read-back + SHA-1 check (required for safe delete)
	int               delete_originals;    // 1 = delete .cue + exclusively-referenced .bin files on verified success
	int               delete_if_chd_exists;// 1 = when output .chd already exists, verify it and delete originals if valid
	int               overwrite;           // 0 = skip if output .chd already exists
	chd_cancel_cb     cancel_cb;           // optional: returns non-zero to cancel running job & delete .tmp
	void             *cancel_userdata;
} chd_convert_opts_t;

// Unified Compression Mode <-> Zstd Level auto-sync helpers (shared by CLI, TUI, Core OSD & tests)
int         chd_comp_mode_default_level(chd_comp_mode_t mode);
int         chd_comp_mode_is_hybrid(chd_comp_mode_t mode);
void        chd_comp_mode_apply(chd_convert_opts_t *opts, chd_comp_mode_t mode);
void        chd_comp_level_apply(chd_convert_opts_t *opts, int level);
const char *chd_comp_mode_name(chd_comp_mode_t mode);
const char *chd_comp_mode_short(chd_comp_mode_t mode);
int         chd_comp_mode_parse(const char *s, chd_comp_mode_t *out);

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
