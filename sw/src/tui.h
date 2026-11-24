#ifndef CHD_ACCEL_TUI_H
#define CHD_ACCEL_TUI_H

#include "accel_backend.h"
#include "chd_writer.h"

typedef struct {
	char              target_dir[CUE_PATH_MAX];
	int               recursive;
	chd_convert_opts_t opts;
} chd_app_config_t;

// Launch interactive ANSI/VT100 + evdev gamepad TUI.
// Returns 0 on normal exit, non-zero on fatal error.
int tui_run(chd_app_config_t *cfg, accel_backend_t *accel);

#endif
