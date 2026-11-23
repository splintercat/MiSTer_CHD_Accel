# Phased Development Roadmap

Building a hardware-accelerated FPGA compression core from scratch is dramatically faster and lower-risk when broken into independently verifiable milestones. Each phase below has a concrete **exit criterion** you can verify before moving on.

---

## Phase 0 — Toolchain & Minimal Framebuffer `.rbf` Bring-Up

**Goal:** Prove the Docker Quartus 17.0.2 build pipeline and verify that loading our custom `.rbf` from a MiSTer Script keeps HDMI alive and lets the ARM read a magic register.

- [ ] Place Intel Quartus 17.0.2 installers in `docker/installers/` and run `./scripts/build.sh image`.
- [ ] Pull MiSTer's `Template_MiSTer` `sys/` directory into `fpga/sys/`.
- [ ] Strip unused emulation logic (`ascal` optional, audio core stubbed) while keeping HDMI + Linux framebuffer passthrough (`fb_en = 1`) intact.
- [ ] Expose a minimal LW HPS-to-FPGA CSR block returning `MAGIC_VER = 0x4348445A` (`"CHDZ"`).
- [ ] Write `sw/scripts/chd_converter.sh` that loads `chd_accel.rbf`, runs a probe binary to read `MAGIC_VER`, and restores `/media/fat/menu.rbf` on exit (`trap EXIT`).

**Exit Gate:** Launching `chd_converter.sh` from MiSTer's **Scripts** menu keeps the console visible on HDMI, prints `FPGA detected: CHDZ v0.1`, and exits cleanly back to the MiSTer menu.

---

## Phase 1 — ARM-Only Reference `createcd` Engine + TUI

**Goal:** Build the complete, 100% `chdman`-compatible software pipeline first (using software `libzstd`, `libFLAC`, `zlib`, `libchdr`, and software SHA-1) with a clean abstraction boundary (`AcceleratorBackend`) so the FPGA engine can drop straight in.

- [ ] Implement recursive `.cue`/`.bin` scanner (case-insensitive, multi-track aware, duplicate-track protection).
- [ ] Implement `.cue` parser (`MODE1/2048`, `MODE1/2352`, `MODE2/2352`, `AUDIO`, `PREGAP`, `POSTGAP`, `INDEX 00/01`).
- [ ] Implement CHD v5 writer (`header`, `CHT2` metadata, compressed hunk map, `cdzs` ECC scrubbing + Zstd + subcode Zlib, configurable `cdfl` FLAC audio).
- [ ] Implement crash-safe pipeline: `.chd.tmp` → `fsync()` → full `libchdr` read-back & SHA-1 verify → atomic `rename()` → verified deletion of `.cue` + referenced `.bin` files.
- [ ] Build the HDMI TUI (using `ncurses` + Linux `/dev/input/event*` gamepad reader so you can drive it with a controller *or* keyboard).

**Exit Gate:** Convert a mixed data+audio multi-track `.bin`/`.cue` (e.g., PS1 or Sega CD) on MiSTer using the software backend; confirm `chdman verify -i output.chd` passes 100% and the game boots in its MiSTer core. Record baseline MB/s throughput on ARM Cortex-A9.

---

## Phase 2 — Verilator RTL: Hardware SHA-1 + Single Fast-Zstd Lane

**Goal:** Design and bit-exact verify the SystemVerilog cores entirely in simulation before touching Quartus timing closure.

- [ ] Implement `rtl/sha1_stream.sv` (FIPS 180-4 streaming SHA-1) and verify against NIST test vectors + full CD image dumps in Verilator.
- [ ] Implement `rtl/zstd_lane/`:
  - `lz77_match_finder.sv` (32 KB M10K history RAM + 4K-entry 4-byte hash table + greedy/lazy match extender)
  - `zstd_seq_lifo.sv` (reverse-order sequence stack)
  - `zstd_fse_enc.sv` (RFC 8878 predefined FSE bitstream encoder for `LL`/`ML`/`OF`)
  - `zstd_frame_packer.sv` (RFC 8878 frame header, raw/RLE literals block, sequences section, incompressible raw-block fallback)
- [ ] Build Verilator testbench (`sim/tb_zstd_lane.cpp`) that feeds real CD-ROM hunks into the RTL, captures output bytes, and decompresses **every single hunk** with standard `libzstd` (`ZSTD_decompress`), asserting byte-for-byte identity with the input!
- [ ] Measure simulated compression ratio vs `zstd -1` and `zstd -3` across representative disc data (PS1, Saturn, Sega CD, PC Engine CD).

**Exit Gate:** 10,000+ real and fuzzed CD hunks (zeros, random incompressible data, repeated patterns, real ISO9660/PS1 game hunks) round-trip with 0 errors through `libzstd` in Verilator.

---

## Phase 3 — DDR3 Scatter-Gather DMA & Parallel Lanes (2–4 Lanes)

**Goal:** Connect multiple Zstd lanes + streaming SHA-1 to MiSTer's `f2h_sdram` DDR3 bridge and integrate into `chd_accel.rbf`.

- [ ] Implement `rtl/chd_dma_engine.sv` (Avalon-MM master on `f2h_sdram0`, 32-byte descriptor ring fetcher, round-robin dispatch to $N$ parallel Zstd lanes, in-order tap into `sha1_stream`).
- [ ] Synthesize and fit in Quartus Prime Lite 17.0.2 via `./scripts/build.sh fpga`:
  - Start with `NUM_LANES = 2` to verify timing closure @ 100 MHz (`quartus_sta` slack > 0).
  - Scale up to `NUM_LANES = 4` (or `6` for 4-frame hunks) based on M10K BRAM utilization and timing slack.
- [ ] Implement `FpgaAcceleratorBackend` in `sw/` talking to `lwhps2fpga` CSRs and MiSTer's reserved DDR3 buffer (`0x3000_0000`).

**Exit Gate:** On-hardware DE10-Nano selftest verifies hardware SHA-1 and hardware Zstd output bit-for-bit against software `libzstd` and `chdman verify`.

---

## Phase 4 — Optimization, Benchmarking & Polish

**Goal:** Tune end-to-end throughput and reliability on real MiSTer hardware.

- [ ] Benchmark ARM-only vs 2-lane FPGA vs 4-lane FPGA on SD card and USB 3.0/2.0 SSD (measuring MB/s, compression ratio, and total conversion time).
- [ ] Overlap ARM SD/USB reads, FPGA Zstd/SHA-1 hunks, ARM `cdfl` audio FLAC encoding, and buffered `.chd.tmp` writes using a 3-stage ring pipeline (`Reader Thread` → `Accelerator/FLAC Workers` → `Writer Thread`).
- [ ] Optional RTL upgrade: leverage the **SuperStationᵒⁿᵉ's 128 MB FPGA SDRAM** to offload per-lane Literal/Sequence scratch buffers out of M10K BRAM, freeing BRAM for a **Huffman literal encoder + multi-way hash chains** (higher compression ratio) or additional parallel lanes.
- [ ] Optional SuperDock future extension: expose a direct raw-sector streaming mode so physical PS1/CD discs inserted into the SuperStationᵒⁿᵉ SuperDock can be ripped and hardware-compressed straight to `.chd` in one pass.
- [ ] Package final release layout for `/media/fat/Scripts/chd_converter.sh` + `/media/fat/Scripts/.chd_accel/`.
