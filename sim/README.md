# `sim/` — Verilator & Icarus Verilog Testbenches

This directory will hold RTL simulation testbenches and golden-vector verification harnesses:
- `tb_sha1_stream.cpp` — FIPS 180-4 + disc-stream SHA-1 verification
- `tb_zstd_lane.cpp` — Feeds real CD-ROM hunks into `zstd_lane` and verifies 100% lossless round-trip via `libzstd` (`ZSTD_decompress`)
- `tb_dma_multi_lane.cpp` — End-to-end descriptor ring + multi-lane out-of-order completion test

Run inside the container via `./scripts/build.sh sim`.
