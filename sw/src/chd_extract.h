#ifndef CHD_ACCEL_EXTRACT_H
#define CHD_ACCEL_EXTRACT_H

#include <stddef.h>
#include <stdint.h>

#include "accel_backend.h"
#include "chd_writer.h"
#include "cue_parser.h"
#include "telemetry.h"

typedef enum {
	EXTRACT_FMT_CUE_SINGLE = 0, // Single .bin + .cue (default)
	EXTRACT_FMT_CUE_SPLIT  = 1, // Redump per-track .bin + .cue
	EXTRACT_FMT_ISO        = 2  // 2048B user data .iso (single data track; auto-falls back to CUE_SINGLE)
} chd_extract_fmt_t;

typedef struct {
	chd_extract_fmt_t format;
	int               overwrite;       // 0 = skip if target .cue/.iso already exists
	int               delete_chd;      // 1 = delete source .chd ONLY after full rawsha1 verify
	chd_cancel_cb     cancel_cb;       // optional: non-zero aborts extraction & cleans up temp files
	void             *cancel_userdata;
} chd_extract_opts_t;

typedef enum {
	EXTRACT_OK             = 0,
	EXTRACT_SKIPPED_EXISTS = 1,
	EXTRACT_CANCELLED      = 3,
	EXTRACT_ERROR          = -1
} chd_extract_result_t;

// Human-readable name for extraction format
const char *chd_extract_fmt_name(chd_extract_fmt_t fmt);

// Fast NEON (16-row P + 8-row Q) / SWAR CD-ROM ECC generator.
// Bit-for-bit identical to libchdr ecc_generate(); writes P & Q parity into `sector[2076..2351]`.
void chd_ecc_generate_fast(uint8_t *sector);

// Fast NEON / scalar 2352-byte CDDA endianness swap (big-endian <-> little-endian).
void chd_byteswap_cdda_sector(uint8_t *dst, const uint8_t *src);

// Scan a file or directory for .chd files (rejecting symlinks, bounded depth, sorted).
int chd_scan_dir(const char *root_dir, int recursive, cue_list_t *list);

// High-speed dual-core NEON + 4 MiB read-ahead + overlapped FPGA HW SHA-1/CRC-16 CHD verifier.
// Used both by post-conversion verification and --delete-existing validation.
// Returns 0 on verified match, 1 on user cancellation, -1 on error / corruption.
int chd_fast_verify_file(const char *chd_path,
                         const uint8_t expected_rawsha1[20],
                         const uint8_t expected_sha1[20],
                         accel_backend_t *accel,
                         chd_telemetry_t *telem,
                         chd_progress_cb progress_cb,
                         void *progress_userdata,
                         chd_cancel_cb cancel_cb,
                         void *cancel_userdata,
                         char *errbuf, size_t errlen);

// Extract a CHD (v3..v5, all codecs: cdzs/cdfl/cdzl/cdlz/etc.) directly into the same folder
// as the .chd file (`<chd_dir>/`) as CUE+BIN (single or split) or 2048B ISO (auto-fallback to
// CUE+BIN), mirroring how compression writes `<disc_name>.chd` alongside source `.cue`/`.iso`.
// Verifies full rawsha1 (FPGA HW SHA-1+CRC-16 by default, ARM SW fallback with --sw) before
// atomic rename & optional --delete-chd. Cleans up all .tmp files on cancel or error.
chd_extract_result_t chd_extract_disc(const char *chd_path,
                                      const chd_extract_opts_t *opts,
                                      accel_backend_t *accel,
                                      chd_telemetry_t *telem_out,
                                      chd_progress_cb progress_cb,
                                      void *progress_userdata,
                                      char *out_primary_path, size_t out_primary_sz,
                                      chd_extract_fmt_t *actual_fmt_out,
                                      char *errbuf, size_t errlen);

#endif
