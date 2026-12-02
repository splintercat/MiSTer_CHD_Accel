#ifndef CHD_ACCEL_TUI_H
#define CHD_ACCEL_TUI_H

#include "accel_backend.h"
#include "chd_extract.h"
#include "chd_writer.h"
#include "disc_id.h"

typedef enum {
	TUI_PAGE_HOME    = 0,  // Neutral landing screen (Ripper + Converter + Extractor)
	TUI_PAGE_CONVERT = 1,  // CUE / BIN / ISO Batch Converter page
	TUI_PAGE_RIP     = 2,  // SuperDock Optical Disc Ripper page
	TUI_PAGE_EXTRACT = 3   // CHD -> CUE/BIN or ISO Extractor page
} tui_page_t;

typedef struct {
	char               target_dir[CUE_PATH_MAX];
	char               extract_dir[CUE_PATH_MAX];
	char               rip_device[256];
	rip_dest_mode_t    rip_dest_mode;
	char               rip_drive_root[128]; // used when rip_dest_mode == RIP_DEST_DRIVE
	char               rip_dest[CUE_PATH_MAX]; // used when rip_dest_mode == RIP_DEST_EXPLICIT
	char               lookup_script[CUE_PATH_MAX];
	int                rip_offline;
	int                rip_eject;
	int                recursive;
	int                extract_recursive;
	int                force_sw;    // 0 = FPGA Accel (default), 1 = ARM Software (OSD O[13])
	tui_page_t         start_page;
	int                core_daemon; // 1 when launched by chd_watcher.sh for _Utility -> chd_accel
	chd_convert_opts_t opts;
	chd_extract_opts_t extract_opts;
} chd_app_config_t;

// Apply MiSTer Core OSD 32-bit status bits to cfg.
// If initial != 0, applies non-default bits without overriding explicit CLI flags.
// If initial == 0, applies only bits that changed relative to prev_osd.
void tui_apply_osd_bits(chd_app_config_t *cfg, uint32_t osd, uint32_t prev_osd,
                        int initial, int *need_rescan_out);

// Launch interactive ANSI/VT100 + evdev gamepad + FPGA HDMI TUI.
// Returns 0 on normal exit, non-zero on fatal error.
int tui_run(chd_app_config_t *cfg, accel_backend_t *accel);

#endif
