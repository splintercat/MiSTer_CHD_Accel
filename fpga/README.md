# `fpga/` — Quartus Project & SystemVerilog RTL

This directory contains the Intel Quartus Prime Lite 17.0.2 project and synthesizable SystemVerilog RTL for `chd_accel.rbf` targeting Cyclone V SE (`5CSEBA6U23I7`, 100 MHz `clk_accel`):

- `chd_accel.qpf` / `chd_accel.qsf` / `files.qip` — Quartus Prime Lite 17.0.2 project configuration and file list
- `chd_accel.sv` — Top-level `emu` module integrating MiSTer `sys/`, 24-bit `hps_io` Core OSD & unified gamepad/PS2 sync, PLL (`clk_sys` / `clk_accel`), `chd_accel_dma`, and `status_video`
- `sys/` — MiSTer FPGA framework shell (HDMI + analog video output, `hps_io`, `DDRAM` interface)
- `rtl/` — Synthesizable SystemVerilog accelerator modules:
  - `chd_accel_dma.sv` — 64-bit `DDRAM` (`f2h_sdram1`) burst DMA & mailbox controller at `0x3000_0000` (320 KiB window), orchestrating 4 Zstd lanes, fused SHA-1/CRC-16/ECC-zero batches, hardware FLAC, HDMI VRAM DMA, and 24-bit OSD/pad polling
  - `zstd_lane.sv` + `zstd_in_ram.sv` + `zstd_fse_rom.svh` — Parameterized RFC 8878 single-block Zstd compression lanes (2-way MRU hash table, 3-repeat-offset tracking, 1-step lazy lookahead, predefined FSE, Raw/RLE fallback)
  - `zstd_huf_enc.sv` — RFC 8878 canonical Huffman literal encoder (3 M10Ks/lane: 4-pass radix sort, `maxBits <= 11` Kraft repair, FSE-64 & direct weight headers, 4-stream / 1-stream emission)
  - `flac_enc.sv` — RFC 9639 0-DSP hardware FLAC frame encoder for `cdfl` audio hunks (4 stereo decorrelation modes, CONSTANT + fixed orders 0–4, 8-partition Rice/Rice2, automatic VERBATIM fallback)
  - `sha1_stream.sv` & `crc16_ccitt.sv` — Hardware FIPS 180-4 streaming SHA-1 and CCITT CRC-16 engines
  - `status_video.sv`, `text_vram.sv`, `font8x16_rom.sv` — 80×30 hardware HDMI/CRT text framebuffer and built-in idle splash screen
  - `chd_mailbox_ddr.sv` — Standalone bring-up mailbox module (used by `tb_mailbox`)

Build inside Docker via `./scripts/build.sh fpga`. See [../docs/ARCHITECTURE.md](../docs/ARCHITECTURE.md).
