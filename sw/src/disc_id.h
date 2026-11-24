#ifndef CHD_ACCEL_DISC_ID_H
#define CHD_ACCEL_DISC_ID_H

#include <stddef.h>
#include <stdint.h>

#include "cd_ripper.h"

typedef enum {
	SYS_UNKNOWN = 0,
	SYS_PSX,
	SYS_SATURN,
	SYS_MEGACD,
	SYS_TGFX16_CD,
	SYS_NEOGEO_CD,
	SYS_3DO,
	SYS_CDI,
	SYS_AUDIO_CD
} disc_system_t;

typedef struct {
	disc_system_t system;
	char          system_name[32];    // e.g. "Sony PlayStation"
	char          mister_folder[32];  // e.g. "PSX", "Saturn", "MegaCD", "TGFX16-CD", "NeoGeo-CD", "3DO", "CD-i"
	char          serial[64];         // normalized serial, e.g. "SCUS-94182"
	char          volume_id[64];      // ISO9660 volume label (trimmed)
	char          internal_title[128];// internal header title (Saturn/MegaCD/PCE/NeoGeo)
	char          resolved_title[256];// online Redump title (or cleaned fallback)
	char          folder_name[256];   // subfolder name (strips trailing "(Disc N)" so multi-disc shares folder)
	char          lookup_source[64];  // e.g. "Redump Online", "Redump Cache", "Disc Header", "Volume Label"
	uint64_t      data_track_bytes;   // Track 1 (or first data track) raw 2352-byte size for revision disambiguation
	int           num_tracks;
	int           has_cdtext;         // 1 if internal_title came from on-disc CD-Text (Audio CD only)
	char          audio_toc[1024];    // Audio CD only: "<leadout+150> <t1+150> ... <tn+150>" for MusicBrainz/GnuDB
} disc_identity_t;

// Inspect the inserted optical disc via `drv` to identify console system, serial, and internal title.
int disc_identify(cd_drive_t *drv, disc_identity_t *id_out);

// Resolve a clean online Redump game title via chd_lookup.py (if available),
// sanitize filename & derive multi-disc-friendly subfolder name.
void disc_resolve_title(disc_identity_t *id, const char *lookup_script_path, int allow_online);

// Sanitize a string for FAT/exFAT filenames and derive folder_name from resolved_title.
void disc_sanitize_names(disc_identity_t *id);

// ============================================================================
// Rip Destination Resolution (MiSTer Priority / Selected Drive / Explicit Path)
// ============================================================================

typedef enum {
	RIP_DEST_MISTER_AUTO = 0, // MiSTer Main_MiSTer priority: usb0..5 -> network -> fat/cifs -> fat
	RIP_DEST_DRIVE       = 1, // User-selected drive root (e.g. /media/usb0 or /media/fat) + auto <System>
	RIP_DEST_EXPLICIT    = 2  // User-selected exact base directory (no <System> appended)
} rip_dest_mode_t;

#define RIP_MAX_DRIVES 10

typedef struct {
	char     root_path[128];  // e.g. "/media/usb0", "/media/fat"
	char     label[64];       // e.g. "/media/usb0 (412 GiB free)"
	uint64_t free_bytes;
} rip_drive_info_t;

// Enumerate currently available MiSTer storage roots in official MiSTer priority order
// (/media/usb0..5 -> /media/network -> /media/fat/cifs -> /media/fat).
// Only includes roots that are mounted / contain a games folder (or /media/fat).
int disc_enumerate_mister_drives(rip_drive_info_t *out, int max_out);

// Normalize CLI --drive shorthand ("usb0", "fat", "sd", "cifs", "network", or "/media/...")
// into a canonical root path.
void disc_normalize_drive_arg(const char *arg, char *out, size_t out_sz);

// Resolve final output game subfolder `out_dir` for an identified disc.
// Also optionally writes a human-readable mode summary into `mode_desc`.
void disc_resolve_rip_dir(const disc_identity_t *id,
                          rip_dest_mode_t mode,
                          const char *drive_root,
                          const char *explicit_dir,
                          char *out_dir, size_t out_dir_sz,
                          char *mode_desc, size_t mode_desc_sz);

#endif
