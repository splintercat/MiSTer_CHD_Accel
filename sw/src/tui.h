#ifndef CHD_ACCEL_TUI_H
#define CHD_ACCEL_TUI_H

#include "accel_backend.h"
#include "chd_writer.h"
#include "disc_id.h"

typedef struct {
	char              target_dir[CUE_PATH_MAX];
	char              rip_device[256];
	rip_dest_mode_t   rip_dest_mode;
	char              rip_drive_root[128]; // used when rip_dest_mode == RIP_DEST_DRIVE
	char              rip_dest[CUE_PATH_MAX]; // used when rip_dest_mode == RIP_DEST_EXPLICIT
	char              lookup_script[CUE_PATH_MAX];
	int               rip_offline;
	int               rip_eject;
	int               recursive;
	chd_convert_opts_t opts;
} chd_app_config_t;

// Launch interactive ANSI/VT100 + evdev gamepad TUI.
// Returns 0 on normal exit, non-zero on fatal error.
int tui_run(chd_app_config_t *cfg, accel_backend_t *accel);

#endif
