# `sw/` — ARM Linux Host Engine, TUI, Ripper, Extractor & MiSTer Scripts

This directory contains the ARMv7 (`arm-linux-gnueabihf` + NEON) companion software, MiSTer wrapper scripts, and security regression test suites:

- `scripts/` — MiSTer entry points and helper utilities:
  - `chd_converter.sh` — MiSTer Scripts entry point for Batch Converter, CHD Extractor, and SSH CLI (loads `chd_accel.rbf` and restores `/media/fat/menu.rbf` on exit)
  - `chd_ripper.sh` — MiSTer Scripts entry point for the SuperDock Optical Disc Ripper
  - `chd_watcher.sh` — Optional low-overhead background daemon enabling direct `_Utility -> chd_accel` Core Menu launches
  - `chd_lookup.py` — Online Redump DAT, MusicBrainz, and GnuDB metadata lookup helper (HTTPS-only with local caching)
- `src/` — C implementation:
  - `main.c` & `tui.c` — CLI modes (`--cli`, `--extract`, `--rip`, `--rip-info`), 4-page interactive HDMI/Console TUI (Home, Ripper, Converter, Extractor), live cancellation, and bidirectional 24-bit Core OSD sync
  - `accel_backend.c` — Shared 320 KiB DDR3 mailbox driver (`0x3000_0000`, `O_SYNC`, `flock` mutual exclusion, ARMv7 32-byte burst copy) for FPGA Zstd/FLAC/SHA-1/CRC-16/HDMI/OSD + dual-core ARM software fallback
  - `fpga_fb.c` — ANSI/VT100 parser rendering 80×30 character cells to FPGA `text_vram` via `CMD_VIDEO_WRITE`
  - `cue_parser.c` — Recursive `.cue`/`.iso` scanner (symlink-safe) and multi-track CUE parser
  - `cd_ripper.c` & `disc_id.c` — Direct `/dev/sr0` MMC SG_IO optical reader, console/CD-Text/TOC auto-identification, and MiSTer drive priority resolution
  - `chd_writer.c` — Double-buffered async CHD v5 writer (`cdzs` + FPGA/ARM `cdfl`), dual-core NEON/SWAR ECC verifier, fused FPGA batch submission, unique `.chd.tmp.XXXXXXXX` atomic commits, and verified-only original deletion
  - `chd_extract.c` — Dual-core NEON + overlapped FPGA HW SHA-1/CRC-16 CHD v3–v5 verifier (`chd_fast_verify_file()`) and extractor (`chd_extract_disc()` -> single `.bin`+`.cue`, split Redump `.bin`+`.cue`, or `.iso`)
  - `chd_probe.c` — Hardware self-test and DDR3 burst benchmark utility
  - `sha1.c` & `telemetry.c` — Software SHA-1 fallback and per-stage micro-telemetry breakdown
- `tests/` — Host security & correctness regression suites (`test_security.c` and `test_security.py`)

Build and deploy workflow:
- `./scripts/build.sh arm` — Cross-compile ARM binaries inside Docker and automatically stage `dist/`
- `./scripts/build.sh package` — Re-stage `dist/` after script-only edits (no recompile needed)
- `./scripts/build.sh deploy <mister-host>` — Push `dist/` to MiSTer over SSH
