# `fpga/` — Quartus Project & SystemVerilog RTL

This directory will hold:
- `chd_accel.qpf` / `chd_accel.qsf` — Intel Quartus Prime Lite 17.0.2 project targeting `5CSEBA6U23I7`
- `sys/` — Minimal MiSTer `Template_MiSTer` HDMI framebuffer (`fb_en = 1`) shell
- `rtl/` — SystemVerilog accelerator modules:
  - `chd_csr.sv` — LW HPS-to-FPGA control/status registers
  - `chd_dma_engine.sv` — `f2h_sdram` scatter-gather DMA arbiter & descriptor ring
  - `sha1_stream.sv` — FIPS 180-4 hardware streaming SHA-1 engine
  - `zstd_lane/` — Parameterized parallel fast-Zstd compression engines

See [../docs/ARCHITECTURE.md](../docs/ARCHITECTURE.md) and [../docs/DEVELOPMENT_ROADMAP.md](../docs/DEVELOPMENT_ROADMAP.md).
