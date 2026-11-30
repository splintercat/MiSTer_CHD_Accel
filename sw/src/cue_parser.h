#ifndef CHD_ACCEL_CUE_PARSER_H
#define CHD_ACCEL_CUE_PARSER_H

#include <stddef.h>
#include <stdint.h>

#define CUE_MAX_TRACKS       99
#define CUE_MAX_FILES        128
#define CUE_PATH_MAX         1024
#define CUE_MAX_TOTAL_FRAMES 540000U // ~120 min CD-ROM upper bound (~1.3 GiB raw); prevents 32-bit size_t overflows
#define CUE_MAX_SCAN_DEPTH   32

typedef enum {
	TRACK_MODE1_2048 = 0,
	TRACK_MODE1_2352,
	TRACK_MODE2_2352,
	TRACK_MODE2_2336,
	TRACK_AUDIO
} cue_track_type_t;

typedef struct {
	int              track_num;
	cue_track_type_t type;
	int              file_index;        // index into cue_disc_t.files[]
	uint64_t         file_offset_bytes; // byte offset of INDEX 01 (or INDEX 00 if present)
	uint64_t         index00_bytes;
	uint64_t         index01_bytes;
	int              has_index00;
	uint32_t         pregap_frames;     // explicit PREGAP + (INDEX 01 - INDEX 00) if separate
	uint32_t         pregap_zero_frames;// explicit PREGAP (not in .bin file; zero-filled)
	uint32_t         postgap_frames;    // explicit POSTGAP (not in .bin file; zero-filled)
	uint32_t         sector_size;       // 2048, 2336, or 2352 in source .bin
	uint32_t         frames;            // total frames in track (excluding pad)
	uint32_t         pad_frames;        // padding to 4-frame CD_TRACK_PADDING boundary
	uint32_t         chd_start_frame;   // starting frame in CHD logical stream
} cue_track_t;

typedef struct {
	char     path[CUE_PATH_MAX];
	uint64_t size_bytes;
} cue_file_t;

typedef struct {
	char        cue_path[CUE_PATH_MAX];
	char        base_dir[CUE_PATH_MAX];
	char        disc_name[256];
	int         is_iso;             // 1 if parsed directly from a standalone .iso file
	cue_file_t  files[CUE_MAX_FILES];
	int         num_files;
	cue_track_t tracks[CUE_MAX_TRACKS];
	int         num_tracks;
	uint32_t    total_frames;       // sum of (frames + pad_frames)
	uint64_t    total_source_bytes; // sum of .bin/.iso sizes
} cue_disc_t;

typedef struct {
	char  **paths;
	size_t  count;
	size_t  cap;
} cue_list_t;

// Parse a .cue sheet (or standalone .iso image) and validate all referenced files exist.
// Returns 0 on success, -1 on error (with reason written to errbuf).
int cue_parse(const char *cue_path, cue_disc_t *disc, char *errbuf, size_t errlen);

// Recursively (or non-recursively) find all *.cue and standalone *.iso files under root_dir,
// sorted alphabetically. Any .iso already referenced by a .cue in the same folder is skipped.
int  cue_scan_dir(const char *root_dir, int recursive, cue_list_t *list);
void cue_list_free(cue_list_t *list);

// Return CHD CHT2 metadata type string ("MODE1_RAW", "MODE1", "MODE2_RAW", "AUDIO", etc.)
const char *cue_track_type_str(cue_track_type_t t);
const char *cue_track_pgtype_str(cue_track_type_t t);

#endif
