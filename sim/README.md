# `sim/` — Verilator RTL Testbenches

This directory contains the Verilator simulation testbenches and golden-vector verification harnesses:

- `tb_mailbox.cpp` — Standalone DDR3 mailbox bring-up test (`chd_mailbox_ddr.sv`)
- `tb_hash_crc.cpp` — FIPS 180-4 streaming SHA-1 (`sha1_stream.sv`) and CCITT CRC-16 (`crc16_ccitt.sv`) golden-vector verification
- `tb_zstd_lane.cpp` — Feeds CD-ROM and stress-test hunks into `zstd_lane.sv` + `zstd_huf_enc.sv` (both Fast and High Huffman+Lazy modes) and verifies 100% lossless round-trip via `libzstd` (`ZSTD_decompress`)
- `tb_flac_enc.cpp` — Verifies `flac_enc.sv` hardware FLAC output bit-for-bit against reference software decoding across stereo modes, predictors, silence, and incompressible noise
- `tb_accel_dma.cpp` — Full end-to-end `chd_accel_dma.sv` testbench covering `CMD_ZSTD_BATCH`, fused `CMD_ZSTD_SHA_BATCH` (ECC-zero + SHA-1 + CRC-16 + Zstd), `CMD_FLAC_ENCODE`, `CMD_SHA1_UPDATE`, `CMD_VIDEO_WRITE`, and 24-bit `CMD_READ_OSD` / `CMD_WRITE_OSD` (including cancel & extract triggers)

Run inside Docker via `./scripts/build.sh sim`.
