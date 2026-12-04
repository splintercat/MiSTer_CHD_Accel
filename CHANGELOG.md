# Changelog

All notable changes to `mister-chd-accel` will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [1.9] - 2026-12-01

### Added

- **Cyclone V FPGA `v1.9` Custom/RLE FSE sequences, 2-step lazy matching, and backward match extension (`fpga/rtl/zstd_seq_fse.sv`, `fpga/rtl/zstd_lane.sv`, `sim/tb_zstd_lane.cpp`)**:
  - Added `zstd_seq_fse.sv` (`~650 ALMs`, `1 M10K` per lane across all 4 parallel Zstd lanes): full RFC 8878 sequence FSE builder supporting **Predefined**, **RLE**, and **Custom FSE-64 (`tableLog=6`)** modes independently per stream (`LL`, `OF`, `ML`), with exact NCount header encoding and pipelined bit-cost comparison against Predefined tables so Custom/RLE is emitted only when strictly smaller.
  - Upgraded `zstd_lane.sv` High Compression mode with **2-step lazy match lookahead** (`ip+1` and `ip+2`), **backward match extension** (`match_pos - 1` into pending literals), and offset-cost-aware tie-breaking.
- **Optional SDRAM Ultra Long-Chain Bitstream (`chd_accel_sdram.rbf`) with Hardware Boot BIST & Auto-Fallback (`fpga/rtl/sdram_ctrl.sv`, `fpga/rtl/sdram_hash_arb.sv`, `fpga/chd_accel_sdram.qsf`, `fpga/chd_accel.sv`, `fpga/rtl/chd_accel_dma.sv`, `sim/sdram_chains_tb_top.sv`, `sim/tb_sdram_chains.cpp`)**:
  - Shipped dual Cyclone V `.rbf` bitstreams in `Scripts/.chd_accel/`:
    - **`chd_accel.rbf` (Standard, NO SDRAM required)**: Keeps all `SDRAM_*` pins tri-stated (`'Z'`), uses on-chip 2-way M10K hash tables, and runs on any SuperStationᵒⁿᵉ / DE10-Nano / MiSTer Pi without SDRAM installed. Closed 100 MHz timing at `40,094 / 41,910 ALMs (96%)`, `488 / 553 M10Ks (88%)`, `65 / 112 DSPs (58%)`, `+0.239 ns` `h2f_user0_clk` setup slack (`102.45 MHz` Fmax, `TNS = 0.000`), `+0.333 ns` `pll_hdmi` slack (`TNS = 0.000`).
    - **`chd_accel_sdram.rbf` (Optional SDRAM Ultra, `USE_SDRAM_CHAINS=1`, `CAPS_SDRAM_CHAINS=0x80`)**: Replaces the 32 M10Ks of on-chip hash tables with a 100 MHz 16-bit SDR SDRAM controller (universal 32/64/128 MB addressing using Col `A[8:0]`, CAS=3, Burst-2, 7.5 µs refresh, 100% `posedge` 2-stage read capture, and 3-tap auto-calibrating hardware boot BIST `sdram_ok`) + 4-lane fair round-robin bank-isolated arbiter (`1 bank/lane`, 2 MiB total) supporting **64K-bucket × 16-deep linked hash chains**. Closed 100 MHz timing at `41,155 / 41,910 ALMs (98%)`, `456 / 553 M10Ks (82%)`, `65 / 112 DSPs (58%)`, `+0.143 ns` `h2f_user0_clk` setup slack (`101.45 MHz` Fmax, `TNS = 0.000`), `+0.239 ns` `pll_hdmi` slack (`TNS = 0.000`).
  - CLI, scripts, TUI, and Core OSD automatically load `chd_accel_sdram.rbf` when `Ultra (SDRAM)` is selected (calling out `(Reload)` in the OSD/TUI) and reload `chd_accel.rbf` automatically if hardware BIST reports no SDRAM present (`sdram_ok == 0`), falling back cleanly to `High (FPGA L6)`.
- **DSP-Accelerated Hardware FLAC LPC-12 Predictor (`fpga/rtl/flac_enc.sv`, `sim/tb_flac_enc.cpp`)**:
  - Upgraded `flac_enc.sv` with a Pass-2B **LPC-12** evaluator using Cyclone V DSP blocks (`22 DSPs`): 6-stage pipelined Welch window + 13-lag autocorrelation (`R[0..12]`), pipelined Q24 Levinson-Durbin solver (`orders 1..12` with `2^-18` ridge regularization and AIC/MDL order selection), RFC 9639 Subset-safe quantization (`12-bit` for 16-bit channels, `11-bit` for 17-bit Side -> strictly `<= 32-bit` math), shared 12-tap pipelined DSP FIR residual scan, and exact 8-partition Rice-8 cost comparison (emits LPC only when strictly smaller than FIXED and VERBATIM).
  - Verified bit-exact in `dr_flac` (`redbook_formants_lpc12` shrinks from `7,544 B / 80.2%` to `6,099 B / 64.8%`, `-19.2%`).
- **Hybrid FPGA+ARM Mode (`L1..L19`), Unified 6-Mode Compression Picker & Bidirectional Auto-Sync (`sw/src/chd_writer.h`, `sw/src/chd_writer.c`, `sw/src/accel_backend.h`, `sw/src/accel_backend.c`, `sw/src/tui.h`, `sw/src/tui.c`, `sw/src/main.c`, `sw/src/chd_probe.c`, `sw/scripts/chd_converter.sh`, `sw/scripts/chd_ripper.sh`, `sw/tests/test_security.c`)**:
  - Added **Hybrid (`FPGA+ARM`)**, **Archival (`Hybrid L12`)**, and **Max (`Hybrid L19`)** modes running dual-core ARMv7 NEON `libzstd` at any level `1..19` overlapped with FPGA HW SHA-1, 4× HW CRC-16, and HW FLAC LPC-12.
  - Expanded MiSTer Core OSD to **32-bit** (`O[24:22]` Compression Mode, `O[29:25]` Zstd Level `1..19`, `CMD_WRITE_OSD` mask `0x3FDF_AEFE`) with bidirectional auto-sync across CLI, TUI, and Core OSD: changing **Compression Mode** auto-updates **Zstd Level** (`Fast->3`, `High->6`, `Ultra->9`, `Archival->12`, `Max->19`, `Hybrid->keep`), while directly adjusting **Zstd Level** auto-switches Compression Mode to **`Hybrid`**.
  - Added CLI flags `--high`, `--fast`, `--ultra` / `--sdram-chains`, `--hybrid`, `--archival`, `--max`, `--compression <mode>`, `--level 1..19`, plus `chd_probe --require-sdram` / `--require-standard` and `[SDRAM-CHAINS]` capability reporting.
  - Added non-destructive multi-mode benchmark wrapper `--test <path>` (alias `--chd-test`, with `--test-modes <csv>`, default `fast,high,ultra,sw`) in `sw/scripts/chd_converter.sh`: snapshots and backs up pre-existing `.chd` files via instant same-FS rename, extracts if needed, runs each mode while automatically switching between `chd_accel.rbf` and `chd_accel_sdram.rbf`, parses telemetry using BusyBox-compatible POSIX `awk` (including multi-disc aggregation), prints a copy-paste-ready Markdown summary table, and restores original `.chd` files untouched while removing only extracted temp files via `EXIT`/`INT`/`TERM` traps.
  - Added Left/Right (plus keyboard `PgUp`/`PgDn` and evdev `L1`/`R1`) full-page scrolling and raised the folder browser listing cap from 512 to 8,192 directories in `sw/src/tui.c` (`browse_folder()` — shared across Converter, Extractor, and Ripper).
  - Added `test_v19_comp_modes_and_osd()` in `sw/tests/test_security.c` covering all 6 modes, level auto-sync, 32-bit OSD pack/unpack, and fallback behavior, plus end-to-end `--test` and BusyBox/mawk POSIX `awk` regression tests in `sw/tests/test_security.py`.

### Changed

- **In-place CHD extraction matching compression folder placement (`sw/src/chd_extract.c`, `sw/src/chd_extract.h`, `sw/src/tui.c`, `sw/tests/test_security.c`, `README.md`, `docs/CHD_SPEC_AND_PIPELINE.md`)**:
  - Updated `chd_extract_disc()` to write extracted `.cue`/`.bin`/`.iso` files directly into the same directory as each `.chd` file (`<chd_dir>/`) instead of creating a nested `<chd_dir>/<disc_name>/` subfolder, matching how conversion writes `.chd` files directly alongside source `.cue`/`.iso` files.

### Security

- **CHD extraction geometry, track-metadata, and overwrite hardening (`sw/src/chd_extract.c`, `sw/tests/test_security.c`)**:
  - Added strict CD-ROM geometry validation in `chd_extract_disc()` (`unitbytes == 2448`, `hunkbytes >= 2448`, `hunkbytes % 2448 == 0`, `logicalbytes % 2448 == 0`) so malformed or non-CD CHDs with `CHT2` metadata cannot write truncated/empty outputs, pass `rawsha1`, and trigger `--delete-chd`.
  - Validated parsed CD track metadata in `parse_chd_cd_tracks()`: enforced `track_num` in `1..99` with no duplicates (preventing split-track `.bin` filename collisions), bounded `frames`/`pad_frames`/`pregap`/`postgap` against `EXTRACT_MAX_TOTAL_FRAMES`, enforced `pregap <= frames` when `pregap_in_file` is set, checked 64-bit cumulative track frame totals against `hdr->logicalbytes / CD_FRAME_SIZE`, and widened track frame/CUE cursor arithmetic to `uint64_t` to eliminate 32-bit overflow wrap.
  - Extended pre-flight `!opts->overwrite` checks in `chd_extract_disc()` to inspect every target `.bin` data file in addition to the primary `.cue`/`.iso` file, switched final commits to non-clobbering `commit_tmp_file()` (`link()`+`unlink()` with FAT/exFAT `lstat()`+`rename()` fallback), and added rollback cleanup for partial non-overwrite multi-track commits.
  - Re-validated `S_ISREG` and captured `fc->file_size` via `fstat()` on the opened `O_NOFOLLOW` descriptor in `fast_chd_open()` to close the `lstat()`-to-`open()` size TOCTOU window.
  - Hardened `sanitize_disc_name()` to strip leading/trailing dots and replace FAT/exFAT-illegal characters (`:`, `*`, `?`, `<`, `>`, `|`) alongside control characters, quotes, and path separators.
- **Rip destination path truncation defense (`sw/src/disc_id.c`)**:
  - Replaced unchecked `snprintf()` path joins in `resolve_under_drive_root()` and `disc_resolve_rip_dir()` with `join_path_checked()`, clearing the output path on overflow instead of silently truncating long `--drive`/`--dest` paths.
- **Accelerator mailbox & NULL-pointer defensive checks (`sw/src/accel_backend.c`)**:
  - Added consistent `!b` and `!b->inflight_active` guards across Zstd/fused/SHA-1 submit and exec helpers to prevent clobbering an in-flight DDR3 mailbox command, and cleared `fpga_has_high_comp` on `fpga_wait_seq()` timeout.

### Fixed

- **Thread-safety & HDMI live progress in CHD verify/extract (`sw/src/chd_extract.c`, `sw/src/chd_writer.c`)**:
  - Eliminated lock-free 64-bit telemetry data races on 32-bit ARM by reading `fc.disk_read_bg_ns` and `ew.bg_write_ns` under `fc.ra_mu` / `ew.mu` (`fast_chd_get_bg_read_ns()` / `ext_writer_get_bg_write_ns()`), and preserved cumulative background write time across split-track extractions.
  - Moved live `VERIFYING`/`EXTRACTING` progress callbacks for HW SHA-1 runs into `sha_pipe_feed_macro()`'s idle-mailbox window (immediately after `sha_pipe_collect()`) so `accel_video_write()` no longer drops HDMI progress updates while a SHA-1 command is in flight.
  - Stopped passing the shared `sub_buf` scratch pointer to both ARM cores in `pw_run_arm_flac()` / `flac_hunk_range()` (passing `NULL` since `sub_is_all_zero == 1`).
- **Compiler warnings resolved cleanly (`sw/src/main.c`, `sw/src/disc_id.c`, `sw/src/tui.c`)**:
  - Resolved all 4 `-Wformat-truncation` warnings (`sub_info[320]` in `main.c`, `"%.63s"` for `lookup_source` and checked path joins in `disc_id.c`, bounded `"%.64s: %.188s"` error formatting in `tui.c`) and the `-Wshadow` inner `now` variable in `tui_wait_event()`.
- **Documentation & regression tests (`README.md`, `docs/ARCHITECTURE.md`, `docs/CHD_SPEC_AND_PIPELINE.md`, `docs/DEVELOPMENT_ROADMAP.md`, `fpga/README.md`, `sim/README.md`, `sw/README.md`, `sw/tests/test_security.c`)**:
  - Updated `docs/ARCHITECTURE.md`, `docs/CHD_SPEC_AND_PIPELINE.md`, `docs/DEVELOPMENT_ROADMAP.md`, `fpga/README.md`, `sim/README.md`, `sw/README.md`, and `README.md` to match the shipped `v1.8` implementation (replacing pre-v1.5 references to ARM-only FLAC, `lwhps2fpga` CSRs, Linux `/dev/fb0`, 32-byte descriptor rings, stale RTL/sim filenames, `PAD:0` in `CHT2`, and removed `last_run.log`/`1.05x` claims with the actual 320 KiB DDR3 mailbox, hardware `flac_enc.sv`, hardware `zstd_huf_enc.sv`, 80×30 `status_video.sv`, measured Cyclone V fit numbers, unique `.chd.tmp.XXXXXXXX` commits, and `.iso`/`.chd` discovery).
  - Documented expected FAT/exFAT filename sanitization and leading/trailing dot stripping behavior for extracted files and folders in `README.md` and `docs/CHD_SPEC_AND_PIPELINE.md`.
  - Added `test_chd_extract_malformed_and_paths()` and expanded `test_chd_extract_roundtrip_and_safety()` in `sw/tests/test_security.c` to cover non-CD CHD geometry rejection, duplicate track numbers, 32-bit frame overflow, truncated `logicalbytes`, pre-existing `.bin` overwrite protection, FAT-illegal/leading-dot extraction renaming, and rip path truncation safety.

## [1.8] - 2026-11-30

### Added

- **Cyclone V FPGA `v1.8` Huffman-coded Zstd literals, 1-step lazy matching, and High/Fast compression mode (`fpga/rtl/zstd_huf_enc.sv`, `fpga/rtl/zstd_lane.sv`, `fpga/rtl/chd_accel_dma.sv`, `fpga/chd_accel.sv`, `fpga/files.qip`, `sim/tb_zstd_lane.cpp`, `sim/tb_accel_dma.cpp`)**:
  - Added `zstd_huf_enc.sv` (3 M10Ks/lane, instantiated across all 4 parallel Zstd lanes): full RFC 8878 canonical Huffman literal encoder with 4-pass 4-bit radix sort, 2-queue optimal tree construction, exact `maxBits <= 11` Kraft repair, both FSE-64 (`tableLog=6`) and Direct 4-bit weight headers, automatic 4-stream (for fast ARM 4X gameplay decode on SuperStation One) and 1-stream selection, and automatic Raw/RLE literal fallback whenever literals are incompressible.
  - Upgraded `zstd_lane.sv` with a `high_comp` mode (`CAPS_ZSTD_HIGH_COMP = 0x40`, `CAPS_FLAGS = 0x7F`) adding 3-repeat-offset checking (`rep1`/`rep2`/`rep3` + `litLength == 0` RFC 8878 special rule), 1-step lazy match lookahead, and Huffman literal encoding while preserving the original fast path (`high_comp = 0`).
  - Pipelined `zstd_huf_enc.sv`, `zstd_lane.sv`, and `flac_enc.sv` (`S_P2_DEC_MUX`) to close 100 MHz timing cleanly on Cyclone V SE (`5CSEBA6U23I7`): `33,474 / 41,910 ALMs (80%)`, `484 / 553 M10Ks (88%)`, `35 / 112 DSPs (31%)`, `+0.300 ns` setup slack (`TNS = 0.000`, `103.09 MHz` Fmax).
  - Wired `high_comp` through `CMD_ZSTD_BATCH` (`arg1[4]`) and `CMD_ZSTD_SHA_BATCH` (`arg0[28]`), and added High (default) vs. Fast compression selection across CLI (`--high`, `--fast`, `--compression high|fast`), TUI (Ripper & Converter pages), and Core OSD (`O[15]`).
- **Hardware-accelerated CHD decompression/extraction to `.cue`/`.bin` or `.iso` (`sw/src/chd_extract.h`, `sw/src/chd_extract.c`, `sw/src/accel_backend.h`, `sw/src/accel_backend.c`, `sw/src/tui.h`, `sw/src/tui.c`, `sw/src/main.c`, `sw/scripts/chd_converter.sh`, `sw/scripts/chd_ripper.sh`, `sw/CMakeLists.txt`)**:
  - Added full CHD v3–v5 extraction (`cdzs`, `cdfl`, `cdzl`, `cdlz`, etc.) into per-disc sibling folders (`<chd_dir>/<disc_name>/`) supporting three output layouts: single `.bin` + `.cue` (default), split per-track Redump `.bin` + `.cue` (`split`), and 2048-byte `.iso` (`iso`, with automatic fallback to single `.bin` + `.cue` on multi-track or audio discs).
  - Implemented a triple-overlapped extraction pipeline combining dual-core ARMv7 NEON hunk decoding + `chd_ecc_generate_fast()` + `chd_byteswap_cdda_sector()`, overlapped FPGA HW SHA-1 + 4× simultaneous HW CRC-16 (`accel_sha1_update_submit_crc()`/`collect_crc()`), and a 16 MiB async raw-FD output writer, with seamless `--sw` software fallback.
  - Added atomic temp-file creation (`O_EXCL | O_NOFOLLOW` `.tmp.XXXXXXXX`), complete `.tmp.*` and empty-folder cleanup on error or live cancellation (`B`/`Esc`/`Q`, Core OSD cancel, or `SIGINT`/`SIGTERM`), and optional `--delete-chd` that deletes source `.chd` files only after verified `rawsha1` match.
  - Expanded MiSTer Core OSD to 24-bit (`O[15]` Compression, `P3: Extract CHD -> CUE/ISO` sub-menu `P3O[17:16]` Source, `P3O[19:18]` Format, `P3O[20]` Delete Source CHD, `P3R[21]` Start Extract; sticky trigger bit `ACCEL_OSD_TRIG_EXTRACT = 0x08`, `CMD_WRITE_OSD` mask `0x00DFAEFE`), added `[3] CHD Extractor` (`TUI_PAGE_EXTRACT`) to the HDMI/TUI menu, and added CLI flags `--extract`, `--extract-format bin|split|iso`, `--delete-chd`, and `--ui-extract`.
- **Extraction & ECC regression test coverage (`sw/tests/test_security.c`)**:
  - Added `test_ecc_generate_fast_exact()` verifying NEON/SWAR Mode 1 & Mode 2 ECC generation byte-for-byte against `libchdr` across 64 randomized sectors.
  - Added `test_chd_extract_roundtrip_and_safety()` covering mixed Mode 2+ECC+Audio FLAC CHD extraction (single, split, and ISO auto-fallback), single-track Mode 1 `.iso` extraction, symlink `.chd` rejection, mid-extraction cancel cleanup, corrupt `.chd` preservation, and verified-only `--delete-chd`.

### Changed

- **Accelerated post-conversion `VERIFYING` & DDR3 burst copy (`sw/src/chd_extract.c`, `sw/src/chd_writer.c`, `sw/src/accel_backend.c`)**:
  - Replaced the single-threaded `libchdr` verification loop in `verify_chd_file()` with `chd_fast_verify_file()`, using a double-buffered `2 × 4 MiB` async background `.chd` reader thread (`POSIX_FADV_SEQUENTIAL`), 16-hunk atomic work-stealing dual-core ARM NEON Zstd/ECC decoding (shared by both `VERIFYING` and `--extract`), zero-copy zero-subcode fast path, and overlapped FPGA HW SHA-1 + 4× HW CRC-16 validation.
  - Added ARMv7 `pld [%[s], #64]` cache prefetching to `ddr_copy_to()` to reduce DDR3 write stall overhead during fused DMA batches.
- **Version bump to `1.8` (`Makefile`, `fpga/chd_accel.sv`, `fpga/rtl/chd_accel_dma.sv`, `sw/src/main.c`, `sw/src/chd_probe.c`, `sw/scripts/chd_converter.sh`, `sw/scripts/chd_lookup.py`, `README.md`)**:
  - Updated release version, FPGA hardware version (`v1.8`), `chd_probe` capability flags (`[FUSED]`, `[HIGH-COMP]`), `--version` banners, GnuDB/HTTP user-agent strings, and README documentation.

## [1.7] - 2026-11-29

### Added

- **Live job cancellation & automatic temp-file cleanup across Screen, Core OSD, and CLI (`fpga/chd_accel.sv`, `fpga/rtl/chd_accel_dma.sv`, `sw/src/accel_backend.h`, `sw/src/accel_backend.c`, `sw/src/chd_writer.h`, `sw/src/chd_writer.c`, `sw/src/tui.c`, `sw/src/fpga_fb.c`, `sw/src/main.c`, `sim/tb_accel_dma.cpp`, `sw/tests/test_security.c`)**:
  - Added `R[14],Cancel Running Job;` to the MiSTer Core OSD menu (`chd_accel.sv`), bumped Cyclone V FPGA hardware version to `v1.7`, latched the rising edge into `CMD_READ_OSD` bit `42` (`ACCEL_OSD_TRIG_CANCEL`), and masked bit 14 in `CMD_WRITE_OSD` (`0xAEFE`).
  - Added on-screen cancellation during running conversions and optical rips: pressing `B` / `Esc` / `Q` displays a non-blocking 4-second confirmation banner (`Press B / Esc / Q again to CANCEL & delete .tmp`), while selecting `Cancel Running Job` in the Core OSD or sending `SIGINT`/`SIGTERM` (Ctrl-C) cancels immediately.
  - Added `CONVERT_CANCELLED` and `chd_cancel_cb` polling at safe idle-mailbox windows across conversion, verification, and `--delete-existing` source hashing; on cancel, any in-flight FPGA batch is drained cleanly, the async writer is aborted, `.chd.tmp.*` files are unlinked and parent-directory `fsync`ed, empty newly-created rip folders are removed, and all original `.cue`/`.bin`/`.iso` files are preserved.
  - Added Verilator RTL tests for the sticky OSD cancel trigger/mask (`sim/tb_accel_dma.cpp`) and C regression tests verifying zero leftover `.chd.tmp.*` files on mid-conversion and mid-verification cancel (`sw/tests/test_security.c`).
- **ARMv7 Cortex-A9 NEON SIMD & dual-core software compression (`sw/CMakeLists.txt`, `sw/src/chd_writer.c`, `sw/src/accel_backend.h`, `sw/src/accel_backend.c`)**:
  - Enabled `-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard` across all ARM cross-compiled targets (`mister-chd-accel`, `chd_probe`, `libzstd`, `libFLAC` at `-O3`, `libchdr`/`miniz`/`lzma`).
  - Added hand-tuned ARM NEON implementations for 16-row P-parity / 8-row Q-parity `ecc_verify_fast()`, `vrev16q_u8` CDDA audio sector byte-swapping (`byteswap_cdda_sector()`), and `vrev16q_u8` + `vmovl_s16` big-endian PCM unpacking in `encode_cdfl_hunk()`.
  - Parallelized ARM software Zstd (`accel_zstd_batch()`) and ARM software FLAC (`PW_JOB_FLAC` in `prep_worker_t`) across both Cortex-A9 cores when running in `--sw` mode or FPGA fallback.

### Changed

- **Version bump to `1.7` (`Makefile`, `fpga/chd_accel.sv`, `fpga/rtl/chd_accel_dma.sv`, `sw/src/main.c`, `sw/scripts/chd_converter.sh`, `sw/scripts/chd_lookup.py`)**:
  - Updated release version, FPGA hardware version (`v1.7`), `--version` banners, and HTTP/GnuDB user-agent strings from `1.6` to `1.7`.

## [1.6] - 2026-11-29

### Added

- **Fused v1.6 FPGA single-pass DMA pipeline (`CMD_ZSTD_SHA_BATCH`) (`fpga/chd_accel.sv`, `fpga/rtl/chd_accel_dma.sv`, `sw/src/accel_backend.h`, `sw/src/accel_backend.c`, `sim/tb_accel_dma.cpp`)**:
  - Bumped Cyclone V FPGA hardware version to `v1.6` (`CAPS_FLAGS = 0x3F`) and added `CMD_ZSTD_SHA_BATCH`, which copies raw 2352-byte sector hunks to DDR3 once and performs SHA-1 hashing (with synthesized 96-byte zero subcodes), per-hunk CRC-16, on-the-fly ECC/sync zeroing, and parallel 4-lane Zstd compression in a single hardware pass.
  - Added Verilator verification coverage for `CMD_ZSTD_SHA_BATCH` in `sim/tb_accel_dma.cpp` and surfaced `+ Fused` in the CLI hardware banner (`sw/src/main.c`).
- **`--delete-existing` CLI option & TUI toggle (`sw/src/main.c`, `sw/src/chd_writer.h`, `sw/src/chd_writer.c`, `sw/src/tui.c`, `sw/scripts/chd_converter.sh`, `README.md`)**:
  - Added `--delete-existing` (and "Delete If CHD Exists" in the Convert TUI page) to verify already-existing `.chd` files and safely remove redundant original `.cue`/`.bin`/`.iso` files when verified (`CONVERT_SKIPPED_DELETED`).
- **Detailed FPGA micro-telemetry & bottleneck breakdown (`sw/src/accel_backend.h`, `sw/src/accel_backend.c`, `sw/src/telemetry.h`, `sw/src/telemetry.c`, `sw/src/fpga_fb.c`, `sw/src/tui.c`, `sw/src/chd_writer.c`)**:
  - Split FPGA path timing into DDR3 copy (`wr`/`rd`), HW Zstd, HW SHA-1/CRC-16, and HW FLAC sub-timers across the live HDMI/TUI status lines and final conversion summary reports, and added a `"VERIFYING"` bottleneck label when verifying existing CHDs.
- **Standalone `package` command (`scripts/build.sh`, `README.md`, `sw/README.md`)**:
  - Added `./scripts/build.sh package` to re-stage `dist/` without recompiling, and updated `./scripts/build.sh arm` and `./scripts/build.sh fpga` to automatically refresh `dist/` after compilation.
- **Security & I/O/compression regression test suites (`sw/tests/test_security.c`, `sw/tests/test_security.py`, `sw/CMakeLists.txt`)**:
  - C test target `test_security` covering device path/injection rejection, multi-disc sanitization, CUE/ISO symlink/traversal/MSF/sparse-size limits, deep recursion, FLAC+Zstd CHD conversion with symlinked `.chd.tmp` protection, `--delete-existing` mismatch vs. match behavior, and ANSI CSI parsing.
  - Python/script test script `sw/tests/test_security.py` covering `chd_lookup.py` `--system` allowlist, HTTPS-only enforcement, leading-dash argument safety, and `bash -n` syntax verification across all shell scripts.

### Changed

- **Host pipeline & I/O performance optimizations (`sw/src/chd_writer.c`)**:
  - Added a 4-wide SWAR CD-ROM P/Q ECC verifier (`ecc_verify_fast()`), a fast native 32-bit 128-bit dedup hash (`dedup_hash128_fast()`), and a dual-core Stage-A prep worker (`prep_worker_t`) that parallelizes dedup hashing and ECC verification across both ARM Cortex-A9 cores.
  - Switched to direct zero-copy sector reads into 32-byte aligned buffers, lazy raw-frame expansion (only on `COMP_NONE` fallback), and enlarged double-buffered async I/O (8 MiB reader, 16 MiB writer) to minimize MiSTer `exfat rw,sync` flush overhead so disk I/O becomes the primary bottleneck.
- **FPGA default idle/splash HDMI screen (`fpga/rtl/status_video.sv`, `docs/ARCHITECTURE.md`)**:
  - Updated the default core screen layout with clear instructions for launching via `Scripts -> chd_converter` / `chd_ripper` or installing the background core watcher (`/media/fat/Scripts/.chd_accel/chd_watcher.sh --install`) over SSH.
- **Release installation documentation (`README.md`)**:
  - Moved "Installing From a Prebuilt Release Zip" to the top of `README.md` and added a warning explaining that `chd_watcher.sh --install` appends to `user-startup.sh` and can be cleanly uninstalled.
- **Version bump to `1.6` (`Makefile`, `sw/src/main.c`, `sw/scripts/chd_converter.sh`, `sw/scripts/chd_lookup.py`)**:
  - Updated package release version, `--version` banners, and HTTP/GnuDB user-agent strings from `1.5` to `1.6`.

### Security

- **Optical tray eject command injection fix (`sw/src/cd_ripper.c`)**: Replaced `system()` in `cd_drive_eject()` with `fork()` + `execv("/usr/bin/eject", ...)` and added device path validation (`/dev/` prefix, no `..`, and `fstat()` block/char device check) in both `cd_drive_open()` and `cd_drive_eject()`.
- **Symlink, temp-file, and path-truncation protections (`sw/src/cue_parser.c`, `sw/src/chd_writer.c`)**:
  - Switched `.cue`/`.bin`/`.iso` resolution and opens to `lstat()` and `O_NOFOLLOW` + `fstat()` `S_ISREG` checks so symlinks cannot escape the disc directory into arbitrary host files.
  - Replaced predictable `<disc>.chd.tmp` creation with `aw_open_unique()` using random suffixes and `O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC`, plus non-clobbering `link()`+`unlink()` commit (with FAT/exFAT fallback) when `--overwrite` is not set.
  - Added `snprintf()` truncation checks on constructed file and directory paths (`safe_join_path`, `mkdir_p`, `final_path`, `tmp_path`, `other_path`, CHT2 metadata strings).
- **Multi-disc ripper path traversal fix (`sw/src/disc_id.c`)**: Hardened `sanitize_fat_name()` to strip leading dots/spaces and reject `.`/`..`, and re-sanitized `folder_name` after stripping `" (Disc "`/`" (Disk "` suffixes (closing the `".. (Disc 1)"` traversal bypass).
- **Lookup argument & network transport hardening (`sw/src/disc_id.c`, `sw/scripts/chd_lookup.py`)**:
  - Switched `disc_resolve_title()` to pass arguments in `--opt=value` form and invoke `/usr/bin/python3` directly when available, preventing leading-dash disc metadata from being misparsed as flags.
  - Removed the insecure `curl -fsSLk` TLS-verification bypass in `chd_lookup.py`, enforced HTTPS-only fetches (including GnuDB), added a 32 MiB response size cap (`--max-filesize` / bounded `read()`), validated `--system` against an explicit allowlist, switched cache writes to `tempfile.NamedTemporaryFile`, and sanitized TSV output fields.
- **32-bit integer overflow & OOM protections (`sw/src/cue_parser.h`, `sw/src/cue_parser.c`, `sw/src/chd_writer.c`)**:
  - Added `CUE_MAX_TOTAL_FRAMES` (`540000`) and MSF minute limits to prevent 32-bit `uint32_t`/`size_t` overflows on crafted multi-track `.cue` sheets or sparse `.iso` images.
  - Added checked arithmetic in `bw_reserve()`, `dedup_init()`, and CHD v5 hunk map allocations (`rawmap`, `rle_syms`, `sym_types`, `hunk_map`).
  - Capped `hdr->hunkbytes` to `1 MiB` and validated `logicalbytes` consistency against `hunkcount * hunkbytes` in `verify_chd_file()`.
  - Keyed `dedup_hash128_fast()` with a per-disc CSPRNG seed from `/dev/urandom` (`random_u32()`) and bounded linear probing in `dedup_lookup_or_insert()`.
- **Hardware DDR3 mailbox mutual exclusion & bounds checks (`sw/src/accel_backend.h`, `sw/src/accel_backend.c`, `sw/src/chd_probe.c`)**:
  - Added kernel-level `flock()` locking on `/var/run/chd_accel_hw.lock` around physical DDR3 `0x30000000` access, and switched `chd_probe --quiet` to read-only `/dev/mem` mapping.
  - Validated hardware-reported output lengths against `OFF_SLOT_STEP` (`24 KiB`) before `ddr_copy_from()`.
- **Build & script hardening (`sw/CMakeLists.txt`, `sw/scripts/chd_watcher.sh`, `scripts/build.sh`)**:
  - Enabled `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2`, `-Wformat -Wformat-security`, `-fPIE -pie`, and `-Wl,-z,relro,-z,now` on `mister-chd-accel` and `chd_probe`.
  - Stopped unlinking active `flock` lockfiles in `chd_watcher.sh`, switched `user-startup.sh` edits to `mktemp`, and moved deploy SSH `ControlPath` into a `chmod 700` `mktemp -d` directory.

### Fixed

- **`--delete-existing` source equivalence verification (`sw/src/chd_writer.c`)**: Added `compute_source_disc_rawsha1()` so `--delete-existing` verifies that an existing `.chd` actually matches the source `.cue`/`.bin`/`.iso` `rawsha1` (not just internal self-consistency) before deleting original files.
- **Bitwriter & verification error handling (`sw/src/chd_writer.c`)**: Checked `bw_init()`, Pass-2 `bw_write()`/`bw_flush()`, and `compute_overall_sha1()` return values; guarded all `telem->verify_ns` dereferences against `NULL`; handled `write() == 0` in `aw_thread_main()`; and used overflow-safe offset bounds checks in `bin_reader_read()`.
- **Stack usage in recursive directory scans (`sw/src/cue_parser.c`, `sw/src/chd_writer.c`)**: Added `CUE_MAX_SCAN_DEPTH` (`32`) and moved ~141 KiB `cue_disc_t` temporaries from stack to heap in `scan_walk()` and `bin_referenced_by_other_cue()`.
- **CLI & framebuffer edge cases (`sw/src/main.c`, `sw/src/accel_backend.c`, `sw/src/fpga_fb.c`)**: Clamped `--level` / `zstd_level` to `1..9`, cleared `fpga_has_fused` and `fpga_has_flac` on mailbox timeout in `fpga_wait_seq()`, and bounded CSI numeric parsing in `fpga_fb_write_ansi()` to avoid signed integer overflow UB.
- **FPGA DMA & FLAC RTL edge cases (`fpga/rtl/chd_accel_dma.sv`, `fpga/rtl/flac_enc.sv`)**:
  - Added `sha_active` state tracking in `chd_accel_dma.sv` so out-of-sequence `CMD_SHA1_UPDATE`, `CMD_SHA1_FINAL`, or `CMD_ZSTD_SHA_BATCH` commands return `STATUS_BAD_ARG` instead of permanently stalling the DMA FSM.
  - Widened FLAC Pass-1 accumulators (`p1_sum`, `p1_best_sum`, `cost_*_r`) by 2 bits in `flac_enc.sv` to prevent 32-bit wrap on worst-case alternating Side channel Order-4 residuals.
