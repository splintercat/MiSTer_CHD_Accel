#ifndef CHD_ACCEL_CD_RIPPER_H
#define CHD_ACCEL_CD_RIPPER_H

#include <stddef.h>
#include <stdint.h>

#include "cue_parser.h"

typedef struct {
	int      fd;
	char     dev_path[256];
	int      num_tracks;
	uint32_t leadout_lba;
	uint32_t track_start_lba[CUE_MAX_TRACKS];
	uint32_t track_frames[CUE_MAX_TRACKS];
	uint32_t track_pregap[CUE_MAX_TRACKS];
	uint8_t  track_ctrl[CUE_MAX_TRACKS];
	cue_track_type_t track_type[CUE_MAX_TRACKS];
	uint32_t recovered_sectors;
	uint32_t blanked_gap_sectors;
} cd_drive_t;

// Open optical drive (e.g. "/dev/sr0"), wait briefly for spin-up, read TOC & track modes.
// Returns 0 on success, -1 on error.
int cd_drive_open(cd_drive_t *drv, const char *dev_path, char *errbuf, size_t errlen);

// Close optical drive fd.
void cd_drive_close(cd_drive_t *drv);

// Eject optical tray (best-effort).
int cd_drive_eject(const char *dev_path);

// Read `count` raw 2352-byte sectors starting at `lba` via SCSI SG_IO READ CD (0xBE).
// `buf` must hold at least count * 2352 bytes.
// Automatically falls back to single-sector retry on burst failure.
// If `allow_gap_blank` is non-zero and a read fails in a pregap/postgap boundary, fills zeros.
// Returns 0 on success, -1 on unrecoverable read error.
int cd_drive_read_raw(cd_drive_t *drv, uint32_t lba, uint32_t count,
                      uint8_t *buf, int allow_gap_blank,
                      char *errbuf, size_t errlen);

// Build a cue_disc_t describing the optical disc TOC (ready for chd_rip_disc()).
void cd_drive_to_cue_disc(const cd_drive_t *drv,
                          const char *out_dir,
                          const char *disc_name,
                          cue_disc_t *disc_out);

#endif
