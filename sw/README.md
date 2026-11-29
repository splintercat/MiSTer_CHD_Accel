# `sw/` — ARM Linux Host Engine, TUI & MiSTer Scripts Wrapper

This directory will hold the DE10-Nano ARMv7 (`arm-linux-gnueabihf`) companion software:
- `scripts/chd_converter.sh` — Entry point launched from MiSTer's `/media/fat/Scripts/` menu (handles `.rbf` loading and `trap EXIT` restoration of `/media/fat/menu.rbf`)
- `src/` — C/C++ implementation:
  - Recursive `.cue`/`.bin` scanner and multi-track `.cue` parser
  - CHD v5 muxer (`cdzs` ECC scrubbing, subcode Zlib, configurable `cdfl` FLAC audio on ARM)
  - `AcceleratorBackend` interface (software reference backend + FPGA `lwhps2fpga`/DDR3 DMA backend)
  - Controller + keyboard HDMI TUI (`/dev/fb0` + `/dev/input/event*`)
  - Atomic `.chd.tmp` → `libchdr` read-back verify → `rename()` → safe source deletion

Build and deploy workflow:
- `./scripts/build.sh arm` — Cross-compile ARM binaries inside Docker and automatically stage `dist/`
- `./scripts/build.sh package` — Re-stage `dist/` after script-only edits (no recompile needed)
- `./scripts/build.sh deploy <mister-host>` — Push `dist/` to MiSTer over SSH
