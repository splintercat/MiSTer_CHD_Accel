# Changelog

All notable changes to `mister-chd-accel` will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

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
