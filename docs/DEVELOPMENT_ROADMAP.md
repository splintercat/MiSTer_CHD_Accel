# Phased Development Roadmap

> **Status (`v1.8`):** Phases 0 through 4 (including 4-lane hardware Huffman + lazy Zstd, hardware FLAC, fused SHA-1/CRC-16/ECC-zero DMA, SuperDock direct-to-CHD optical ripping, 80×30 FPGA HDMI/CRT TUI + 24-bit Core OSD, live cancellation, and hardware-verified CHD extraction) are **complete and verified on SuperStationᵒⁿᵉ + SuperDock hardware**. The checklist below tracks completed milestones alongside optional future enhancements (such as 128 MB FPGA SDRAM offload).

---

## Phase 0 — Toolchain & Hardware Bring-Up (`Complete`)

**Goal:** Prove the Docker Quartus 17.0.2 build pipeline, keep HDMI alive with a custom `.rbf`, and verify ARM↔FPGA communication.

- [x] Place Intel Quartus 17.0.2 installers in `docker/installers/` and build the self-contained Docker image (`./scripts/build.sh image`).
- [x] Integrate MiSTer's `sys/` shell into `fpga/sys/` and add an 80×30 hardware HDMI/CRT text framebuffer (`status_video.sv`, `text_vram.sv`, `font8x16_rom.sv`).
- [x] Expose a shared DDR3 mailbox at `0x3000_0000` returning `MAGIC = 0x4348445A` (`"CHDZ"`), version/caps, and a live 100 MHz heartbeat (`chd_mailbox_ddr.sv` → `chd_accel_dma.sv`).
- [x] Write `sw/scripts/chd_converter.sh` and `sw/src/chd_probe.c` to load `chd_accel.rbf`, run hardware self-tests, and restore `/media/fat/menu.rbf` on exit.

---

## Phase 1 — ARM Reference `createcd` Engine + Interactive TUI (`Complete`)

**Goal:** Build a 100% `chdman`-compatible software pipeline with a clean `accel_backend` abstraction boundary.

- [x] Implement symlink-safe recursive `.cue`/`.iso` scanner and multi-track `.cue` parser (`MODE1/2048`, `MODE1/2352`, `MODE2/2352`, `MODE2/2336`, `AUDIO`, `PREGAP`, `POSTGAP`, `INDEX 00/01`).
- [x] Implement CHD v5 writer (`header`, `CHT2` metadata, compressed hunk map, `cdzs` ECC scrubbing + Zstd + subcode Zstd, `cdfl` FLAC audio + raw Deflate subcode).
- [x] Implement crash-safe pipeline: unique `.chd.tmp.XXXXXXXX` (`O_EXCL | O_NOFOLLOW`) → `fsync()` → full `libchdr` read-back & SHA-1 verify → atomic non-clobbering commit → verified-only deletion of `.cue`/`.bin`/`.iso`.
- [x] Build the interactive ANSI/HDMI TUI (`tui.c`, `fpga_fb.c`) with Linux `/dev/input/event*` + FPGA `hps_io` gamepad/PS2 input and live 24-bit MiSTer Core OSD sync.

---

## Phase 2 — Verilator RTL: Hardware SHA-1, CRC-16, Zstd & FLAC (`Complete`)

**Goal:** Design and bit-exact verify the SystemVerilog accelerator engines in Verilator before Quartus timing closure.

- [x] Implement `fpga/rtl/sha1_stream.sv` (FIPS 180-4 streaming SHA-1) and `fpga/rtl/crc16_ccitt.sv`, verified in `sim/tb_hash_crc.cpp`.
- [x] Implement `fpga/rtl/zstd_lane.sv` + `zstd_in_ram.sv` + `zstd_fse_rom.svh` + `zstd_huf_enc.sv` (2-way MRU hash table, 3-repeat-offset tracking, 1-step lazy matching, RFC 8878 canonical Huffman literals, predefined FSE sequences, and automatic Raw/RLE fallback), verified byte-for-byte against `libzstd` in `sim/tb_zstd_lane.cpp`.
- [x] Implement `fpga/rtl/flac_enc.sv` (0-DSP RFC 9639 hardware FLAC frame encoder for `cdfl` audio hunks), verified in `sim/tb_flac_enc.cpp`.

---

## Phase 3 — DDR3 Burst DMA & 4 Parallel Lanes (`Complete`)

**Goal:** Connect all hardware engines to MiSTer's 64-bit `DDRAM` (`f2h_sdram1`) bus and close 100 MHz timing in Quartus 17.0.2.

- [x] Implement `fpga/rtl/chd_accel_dma.sv` driving 4 parallel Zstd lanes (`NUM_LANES = 4`), fused single-copy `CMD_ZSTD_SHA_BATCH` (on-the-fly ECC-zero + SHA-1 + CRC-16 + Zstd), `CMD_FLAC_ENCODE`, `CMD_SHA1_UPDATE`, `CMD_VIDEO_WRITE`, and 24-bit `CMD_READ_OSD` / `CMD_WRITE_OSD`, verified in `sim/tb_accel_dma.cpp`.
- [x] Synthesize and fit in Quartus Prime Lite 17.0.2 (`v1.8`: `33,474 / 41,910` ALMs [80%], `484 / 553` M10Ks [88%], `35 / 112` DSPs [31%], `103.09 MHz` Fmax, `+0.300 ns` setup slack).
- [x] Integrate `sw/src/accel_backend.c` over the 320 KiB shared DDR3 mailbox (`0x3000_0000`) with ARMv7 32-byte burst copy and kernel `flock()` locking.

---

## Phase 4 — Optimization, SuperDock Ripping, Extraction & Hardening (`Complete`)

**Goal:** Maximize end-to-end throughput, add optical ripping and CHD extraction, and harden I/O and safety paths.

- [x] Overlap double-buffered async I/O (`8 MiB` reader, `16 MiB` writer), dual-core ARM Cortex-A9 NEON prep/ECC/SW-fallback workers, and non-blocking FPGA DMA batches.
- [x] Add direct SuperDock `/dev/sr0` → FPGA → `.chd` optical ripping (`cd_ripper.c`, `disc_id.c`, `chd_lookup.py`, `chd_ripper.sh`) with Redump/MusicBrainz/GnuDB lookup and MiSTer drive priority placement.
- [x] Add hardware-accelerated CHD v3–v5 extraction (`chd_extract.c` -> single `.bin`+`.cue`, split Redump `.bin`+`.cue`, or `.iso`) and accelerated post-conversion verification (`chd_fast_verify_file()`).
- [x] Add live job cancellation (on-screen confirmation, Core OSD trigger, `SIGINT`/`SIGTERM`), security hardening, and host C/Python regression test suites (`sw/tests/test_security.c`, `sw/tests/test_security.py`).
- [x] Package MiSTer SD-root release layout (`./scripts/build.sh package` & `./scripts/build.sh release`).

---

## Optional Future Enhancements

- [ ] **128 MB FPGA SDRAM offload (`SDRAM_*` pins):** Optionally offload deep multi-way LZ77 hash chains into SuperStationᵒⁿᵉ's built-in 128 MB BGA SDRAM (while retaining a non-SDRAM fallback or auto-detect for standard DE10-Nano boards without SDRAM).
