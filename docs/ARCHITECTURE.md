# System & FPGA Architecture (`mister-chd-accel`)

## 1. Platform Constraints: SuperStationᵒⁿᵉ / DE10-Nano (Cyclone V SE)

This project targets the **Retro Remake SuperStationᵒⁿᵉ + SuperDock** and remains compatible with **any standard DE10-Nano / MiSTer Pi board (with or without an SDRAM module installed)**, built around the **Intel Cyclone V SE `5CSEBA6U23I7`** SoC:

> **SDRAM Architecture (`v1.9` Dual-`.rbf` Strategy):**
> - **`chd_accel.rbf` (Standard, default — NO SDRAM required):** Keeps all `SDRAM_*` pins tri-stated (`'Z'`). Runs 4 parallel Zstd lanes (2-way on-chip M10K hash tables + Huffman literals + Custom/RLE FSE sequences + 2-step lazy matching + backward extension), DSP-accelerated FLAC LPC-12, streaming SHA-1/CRC-16, and the 80×30 HDMI/CRT framebuffer purely on on-chip Cyclone V M10K BRAM (`488 / 553`) + HPS DDR3 (`0x3000_0000`). Works on **any** SuperStationᵒⁿᵉ, DE10-Nano, or MiSTer Pi without SDRAM installed.
> - **`chd_accel_sdram.rbf` (Optional Ultra SDRAM Long-Chains, `USE_SDRAM_CHAINS=1`):** Removes the 32 M10Ks of on-chip hash tables (`456 / 553` M10Ks) and adds a 100 MHz 16-bit SDR SDRAM controller (`sdram_ctrl.sv`, universal 32/64/128 MB addressing + 2-word hardware boot BIST `sdram_ok`) and 4-lane bank-isolated arbiter (`sdram_hash_arb.sv`) for **64K-bucket × 16-deep linked hash chains** (`2 MiB` total). Automatically loaded when the user picks `Ultra (SDRAM)` (`--ultra` / TUI / Core OSD) and automatically falls back to `chd_accel.rbf` (`High L6`) if hardware BIST reports no SDRAM present.

| Resource | Available on SuperStationᵒⁿᵉ | Notes |
| :--- | :--- | :--- |
| **Logic Elements (LEs)** | ~110,000 (41,910 ALMs) | Shared with MiSTer `sys/` HDMI/analog video shell (`~96%` ALMs in `v1.9`) |
| **Embedded RAM (M10K)** | 553 blocks (5,530 Kbits / ~691 KB) | `488 / 553` (`88%`) in `chd_accel.rbf`; `456 / 553` (`82%`) in `chd_accel_sdram.rbf` |
| **MLAB (Distributed RAM)** | ~621 Kbits | Small FIFOs, FSE tables, and pipeline stages |
| **Variable-Precision DSPs** | 112 blocks | `65 / 112` (`58%`) in `v1.9` — Zstd Knuth hash + FSE divides + FLAC Welch/autocorr/LPC-12 FIR + MiSTer `ascal`/`audio_out` |
| **FPGA-Local SDRAM** | **128 MB built-in BGA SDRAM** (16-bit @ 100 MHz) | Unused (tri-stated `'Z'`) in `chd_accel.rbf`; optionally used in `chd_accel_sdram.rbf` (`2 MiB` = 4 banks × 64K × 16-deep hash chains; universal 32/64/128 MB addressing + boot BIST) |
| **HPS CPU** | Dual-core ARM Cortex-A9 @ 800 MHz | Runs MiSTer Linux (ARMv7 hard-float + NEON SIMD) |
| **HPS DDR3** | 1 GB DDR3-800 (shared) | Accessed by FPGA over `f2h_sdram1` (`DDRAM_*`, 64-bit @ 100 MHz) at `0x3000_0000` |
| **Video Output** | HDMI + 24-bit ADV7125 Analog DAC (VGA/DIN10/Component/Composite) | Driven by the FPGA's built-in 80×30 hardware text renderer (`status_video.sv`) via MiSTer `sys/` |
| **Networking** | Built-in Wi-Fi + Ethernet | Enables `./scripts/build.sh deploy <ip>` over SSH and online Redump/MusicBrainz/GnuDB lookups |

---

## 2. Why a Hybrid ARM + Custom `.rbf` Co-Design

Standard MiSTer `.rbf` cores cannot directly traverse directories, read `/dev/sr0` optical drives, create `.chd` files, or safely delete `.bin`/`.cue`/`.iso` files on `/media/fat` or `/media/usb*` — those operations live on the ARM Linux side (HPS).

Conversely, the DE10-Nano's HDMI transmitter (ADV7513) and analog video DAC are physically wired to the **FPGA**, not the ARM HPS. When `chd_accel.rbf` is loaded (either by `Scripts -> chd_converter` / `chd_ripper` or directly via `_Utility -> chd_accel`), the FPGA renders its own **80×30 hardware text framebuffer** (`status_video.sv` + `text_vram.sv` + `font8x16_rom.sv`), showing an idle splash screen on boot and live ANSI-parsed TUI/progress frames pushed from ARM via `CMD_VIDEO_WRITE`.

```mermaid
flowchart LR
    subgraph HPS["ARM Cortex-A9 (MiSTer Linux, Dual-Core NEON)"]
        TUI["TUI / CLI / Watcher\n(ANSI -> 80x30 Cells,\nevdev + hps_io Pad/OSD)"]
        IO["CUE/ISO Scanner,\nOptical Ripper (/dev/sr0),\nCHD Writer & Extractor"]
        DRV["accel_backend.c\n(/dev/mem O_SYNC + flock\n320 KiB @ 0x3000_0000)"]
    end

    subgraph DDR["Shared HPS DDR3 (320 KiB Window @ 0x3000_0000)"]
        MBX["Mailbox Words 0..10\n+ 4x 24 KiB In/Out Slots\n+ 80 KiB SHA-1 Buffer\n+ 4.8 KiB Text VRAM"]
    end

    subgraph FPGA["Cyclone V FPGA (chd_accel.rbf / chd_accel_sdram.rbf @ 100 MHz)"]
        DMA["chd_accel_dma.sv\n(DDRAM 64-bit Burst Master)"]
        Z["4x zstd_lane.sv\n(+ zstd_huf_enc + zstd_seq_fse\n+ optional SDRAM 64Kx16 chains)"]
        FLAC["flac_enc.sv\n(RFC 9639 + DSP LPC-12)"]
        SHA["sha1_stream.sv +\ncrc16_ccitt.sv"]
        VID["status_video.sv +\ntext_vram.sv (80x30)\n-> MiSTer sys/ HDMI+CRT"]
        OSD["hps_io 32-bit OSD\n& Unified Gamepad/PS2"]
    end

    TUI --> IO --> DRV
    DRV <-->|"ARMv7 32B ldmia/stmia Bursts"| MBX
    MBX <-->|"f2h_sdram1 64-bit AXI"| DMA
    DMA <--> Z
    DMA <--> FLAC
    DMA --> SHA
    DMA --> VID
    OSD <--> DMA
```

### Bitstream Lifecycle (Scripts Menu, Direct Core Launch & SSH CLI)

1. **Scripts Menu (`chd_converter.sh` / `chd_ripper.sh`) or SSH CLI:**
   - Loads `_Utility/chd_accel.rbf` into the FPGA (via `/dev/MiSTer_cmd` `load_core` when `Main_MiSTer` is running, or `/sys/class/fpga_manager/fpga0`), then launches `mister-chd-accel`.
   - `mister-chd-accel` acquires an exclusive `flock()` lock on `/var/run/chd_accel_hw.lock`, maps the 320 KiB DDR3 shared window at `0x3000_0000` (`O_SYNC`), verifies `MAGIC = "CHDZ"` and live heartbeat, and renders the interactive 80×30 TUI (Home, Ripper, Batch Converter, CHD Extractor) directly to `text_vram` via `CMD_VIDEO_WRITE` (while also mirroring ANSI output to the terminal).
   - On exit (or `SIGINT`/`SIGTERM`), the wrapper script restores `/media/fat/menu.rbf` (unless `--keep-core` is specified).
2. **Direct Core Launch (`_Utility -> chd_accel`):**
   - `status_video.sv` immediately displays the built-in idle splash screen on HDMI/CRT.
   - If the optional background watcher (`chd_watcher.sh`) is installed, it detects `CHDAccel` in `/tmp/CORENAME` and launches `mister-chd-accel --core-daemon --ui-home`, which live-syncs bidirectionally with the 24-bit MiSTer Core OSD (`P1` Rip, `P2` Convert, `P3` Extract, and top-level Engine/Compression/Codec/Hunk/Cancel switches) and yields automatically on core switch.

---

## 3. Hardware/Software Work Partition

| Task | Owner | Rationale |
| :--- | :--- | :--- |
| Recursive folder scan, `.cue`/`.iso`/`.chd` parsing, optical `/dev/sr0` SG_IO ripping | **ARM (HPS)** | Complex POSIX/filesystem/MMC-SCSI logic; negligible CPU cost |
| CD-ROM ECC verification & on-the-fly ECC/sync zeroing | **ARM NEON/SWAR + FPGA DMA** | ARM verifies Mode 1/2 P/Q ECC in parallel across both cores (`ecc_verify_fast()`); in fused `CMD_ZSTD_SHA_BATCH` mode, FPGA DMA zeroes verified sync/ECC bytes on the fly while feeding Zstd |
| **Zstd block compression (`cdzs` main data)** | **FPGA (4 Parallel Lanes)** *(or dual-core ARM `libzstd` L1–L19 in Hybrid/Archival/Max/`--sw` modes)* | Highest CPU hotspot; 4 parallel lanes with Fast, High (Custom/RLE FSE + Huffman + 2-step lazy + backward ext), and optional SDRAM Ultra (64K×16-deep chains) |
| **Subcode compression (`cdzs` Zstd / `cdfl` raw Deflate)** | **ARM (HPS)** | Tiny payload (384–768 B/hunk, typically all zeros → pre-compressed once and cached) |
| **CD Audio FLAC (`cdfl`)** (default for audio) | **FPGA (`flac_enc.sv`)** *(dual-core ARM NEON `libFLAC` fallback in `--sw` mode)* | Dedicated DSP-accelerated RFC 9639 FLAC encoder (`CMD_FLAC_ENCODE`, 1–4 hunks/batch) evaluating all 4 stereo modes, FIXED 0–4, and Welch/Levinson-Durbin **LPC-12** with exact Rice-8 bit-cost comparison |
| **CD Audio Zstd (`cdzs`)** (when selected) | **FPGA (4 Parallel Lanes)** | Byte-swapped PCM streamed into the same 4 Zstd lanes |
| **Streaming SHA-1 (`rawsha1`) + per-hunk CCITT CRC-16** | **FPGA (`sha1_stream.sv` + `crc16_ccitt.sv`)** | Computed simultaneously in hardware during fused conversion (`CMD_ZSTD_SHA_BATCH`) and overlapped verify/extract (`CMD_SHA1_UPDATE`) |
| **CHD v5 header, hunk map, `CHT2` metadata, CHD decompression/extraction & safe delete** | **ARM (HPS, Dual-Core NEON)** | Requires POSIX filesystem semantics (`O_EXCL`, `fsync`, atomic commit, `unlink`) and `libchdr`/NEON decoding |
| **80×30 HDMI/CRT UI, 24-bit Core OSD & Gamepad/PS2 Input** | **FPGA (`status_video.sv`, `hps_io`) + ARM (`fpga_fb.c`, `tui.c`)** | Hardware character-cell display + `hps_io` joystick/PS2/OSD bridged through the DDR3 mailbox |

---

## 4. HPS-to-FPGA Interface & Shared DDR3 Mailbox (`0x3000_0000`)

Instead of using the slow Lightweight HPS-to-FPGA bridge (`lwhps2fpga`) or requiring a custom Linux kernel module, **both control and data share a single 320 KiB slice of MiSTer's reserved upper HPS DDR3** (`0x3000_0000`–`0x3004_FFFF`, accessed by the FPGA as a 64-bit Avalon-MM burst master on `DDRAM_*` / `f2h_sdram1` at 100 MHz, and by ARM user-space via `/dev/mem` `mmap(..., O_SYNC)` with ARMv7 32-byte `ldmia`/`stmia` bursts and `/var/run/chd_accel_hw.lock` mutual exclusion).

### 4.1 Mailbox Header Words (`0x3000_0000` – `0x3000_0057`)

| Offset | Word | Direction | Contents |
| :--- | :---: | :---: | :--- |
| `+0x00000` | Word 0 | FPGA → ARM | `{VER_MAJ[7:0], VER_MIN[7:0], NUM_LANES[7:0], CAPS_FLAGS[7:0], MAGIC="CHDZ" (0x4348445A)}` (`v1.9`: `0x7F` standard, `0xFF` when `chd_accel_sdram.rbf` BIST passes `CAPS_SDRAM_CHAINS=0x80`) |
| `+0x00008` | Word 1 | FPGA → ARM | `heartbeat_cnt[63:0]` (live counter incremented at 100 MHz) |
| `+0x00010` | Word 2 | ARM → FPGA | `{cmd_seq[31:0], cmd_opcode[31:0]}` (doorbell; polled every 128 cycles ≈ 1.28 µs) |
| `+0x00018` | Word 3 | ARM → FPGA | `cmd_arg0[63:0]` |
| `+0x00020` | Word 4 | FPGA → ARM | `{ack_seq[31:0], status_code[31:0]}` (`0` = OK, non-zero = `STATUS_BAD_ARG` / `STATUS_BAD_OP`) |
| `+0x00028` | Word 5 | FPGA → ARM | `resp_val0[63:0]` |
| `+0x00030` | Word 6 | FPGA → ARM | `sha1_digest_w0 = {h0[31:0], h1[31:0]}` |
| `+0x00038` | Word 7 | FPGA → ARM | `sha1_digest_w1 = {h2[31:0], h3[31:0]}` |
| `+0x00040` | Word 8 | FPGA → ARM | `sha1_digest_w2 = {h4[31:0], 32'd0}` |
| `+0x00048` | Word 9 | ARM → FPGA | `cmd_arg1[63:0]` |
| `+0x00050` | Word 10 | FPGA → ARM | `resp_val1[63:0]` (per-hunk CRC-16 results `{crc3, crc2, crc1, crc0}` for `CMD_ZSTD_SHA_BATCH`) |

### 4.2 DDR3 Data Buffers (`0x3000_1000` – `0x3004_FFFF`)

| Offset | Size | Purpose |
| :--- | :---: | :--- |
| `+0x01000` + `k * 0x6000` (`k = 0..3`) | 4 × 24 KiB | Lane `k` input slot (Zstd up to `20,480 B`, fused CD base hunks `9,408`/`18,816 B`, or FLAC audio hunks) |
| `+0x19000` + `k * 0x6000` (`k = 0..3`) | 4 × 24 KiB | Lane `k` output slot (compressed Zstd or FLAC frames) |
| `+0x31000` | 80 KiB (`81,920 B`) | Streaming SHA-1 + simultaneous 4× per-hunk CRC-16 buffer (`CMD_SHA1_UPDATE`) |
| `+0x45000` | 4,800 B (600 words) | 80×30 HDMI/CRT text framebuffer cells (`CMD_VIDEO_WRITE`) |

### 4.3 Supported Mailbox Opcodes (`chd_accel_dma.sv`)

| Opcode | Name | Function |
| :---: | :--- | :--- |
| `0x00` / `0x01` / `0x02` | `CMD_NOP` / `CMD_PING_XOR` / `CMD_ADD_ONE` | Mailbox liveness & self-test (`chd_probe`) |
| `0x10` | `CMD_ZSTD_BATCH` | Parallel 1–4 lane Zstd (`arg1[3:0]` lane mask, `arg1[4]` `high_comp`) |
| `0x11` | `CMD_ZSTD_SHA_BATCH` | Fused single-copy pass: hashes raw hunks + synthesized 96 B zero subcodes in `sha1_stream`, computes 4× CRC-16 (`Word 10`), zeroes ECC/sync per `arg1` bitmasks on the fly, and launches parallel Zstd lanes (`arg0[28]` `high_comp`) |
| `0x20` / `0x21` / `0x22` | `CMD_SHA1_INIT` / `UPDATE` / `FINAL` | Streaming SHA-1 + optional 4× per-hunk CRC-16 (up to 80 KiB/call; used for overlapped `VERIFYING` and `--extract`) |
| `0x30` | `CMD_VIDEO_WRITE` | Burst-DMAs 1–600 words from `+0x45000` into `text_vram` (`0` restores hardware splash screen) |
| `0x31` / `0x32` | `CMD_READ_OSD` / `CMD_WRITE_OSD` | Reads 32-bit OSD switches (`O[24:22]` Compression Mode, `O[29:25]` Zstd Level `1..19`) + sticky triggers (`rip`/`conv`/`cancel`/`extract`) + live/edge gamepad state; writes back 32-bit OSD options (`0x3FDF_AEFE` mask) |
| `0x40` | `CMD_FLAC_ENCODE` | Hardware FLAC batch encode for 1–4 audio hunks (`arg0` = 1 or 2 frames/hunk, `arg1[3:0]` = slot mask) |

---

## 5. Parallel Zstd (`v1.9` Custom FSE + Lazy2 + Optional SDRAM Chains) & DSP FLAC LPC-12

### 5.1 RFC 8878 Compliant Single-Block Zstd Lanes (`zstd_lane.sv` + `zstd_huf_enc.sv` + `zstd_seq_fse.sv`)
Each CD hunk (`9,408 B` for 4 frames or `18,816 B` for 8 frames, up to `MAX_IN_BYTES = 20,480 B`) fits inside **a single RFC 8878 Zstd block** and is compressed independently (so dictionary offsets never exceed the hunk size):

- **Fast Mode (`high_comp = 0`):** Greedy 2-way MRU 4-byte Knuth-hash LZ77 matching + repeat-offset tracking (`rep1=1, rep2=4, rep3=8`), Raw or RLE literals, Predefined FSE sequences (`LL`/`ML`/`OF`), and automatic RLE-block / Raw-block fallback whenever compression does not shrink the block.
- **High Compression Mode (`high_comp = 1`, `v1.9` default, `CAPS_ZSTD_HIGH_COMP = 0x40`):**
  - Adds full 3-repeat-offset checking (including the RFC 8878 `litLength == 0` special repeat rule), **2-step lazy match lookahead** (`ip+1` and `ip+2`), **backward match extension** into pending literals, and offset-cost tie-breaking.
  - Adds **`zstd_huf_enc.sv`** (3 M10Ks/lane): full RFC 8878 canonical Huffman literal encoder with 4-pass 4-bit radix sort, 2-queue optimal tree construction, exact `maxBits <= 11` Kraft repair, FSE-64 (`tableLog = 6`) / Direct 4-bit weight headers, automatic **4-stream** (when `total_lits >= 256`) or 1-stream emission, and Raw/RLE fallback.
  - Adds **`zstd_seq_fse.sv`** (1 M10K/lane): full RFC 8878 sequence FSE builder choosing **Predefined**, **RLE**, or **Custom FSE-64 (`tableLog = 6`)** independently for `LL`, `OF`, and `ML` with exact NCount header cost checking.
- **Ultra SDRAM Mode (`chd_accel_sdram.rbf`, `USE_SDRAM_CHAINS = 1`, `CAPS_SDRAM_CHAINS = 0x80`):**
  - Replaces the 2-way on-chip M10K hash tables with a **64K-bucket × 16-deep linked hash chain** per lane stored in 16-bit FPGA SDRAM (`1 dedicated bank/lane`, `2 MiB` total via `sdram_ctrl.sv` + `sdram_hash_arb.sv`), using universal 32/64/128 MB addressing (`Col A[8:0]`) and 2-word boot BIST (`sdram_ok`).
- **Hybrid / Archival / Max Modes (`ARM L1–L19` + FPGA HW SHA-1/CRC-16/FLAC):**
  - Runs dual-core ARMv7 NEON `libzstd` at any level `1..19` (`Archival = L12`, `Max = L19`, or custom `--level 1..19`) overlapped with non-blocking FPGA HW SHA-1, 4× HW CRC-16, and DSP-accelerated HW FLAC LPC-12.

### 5.2 Per-Lane Pipeline Stages (`100 MHz`)

```mermaid
flowchart LR
    IN["DDR3 Burst In\n(64-bit -> 1 B/clk\n+ optional ECC-zero)"] --> WIN["zstd_in_ram\n(20 KB True Dual-Port\nM10K)"]
    IN --> HASH["4-Byte Knuth Hash\n(DSP mult)"]
    HASH --> HT["Hash Table\n(2x2048 M10K Standard OR\n64Kx16 SDRAM Chains)"]
    HT --> MATCH["Match Verifier\n(3-Rep + 2-Step Lazy +\nBackward Extension)"]
    WIN --> MATCH
    MATCH --> LIT["lit_mem\n(20 KB M10K)"]
    MATCH --> SEQ["seq_mem\n(4096 x 46b M10K)"]
    LIT --> HUF["zstd_huf_enc.sv\n(3 M10Ks: Radix Sort,\nKraft<=11, FSE-64/Dir,\n4-Stream Huffman)"]
    SEQ --> FSE["zstd_seq_fse.sv\n(1 M10K: Predef/RLE/\nCustom FSE-64 Seq)"]
    HUF --> PACK["out_mem Packer\n(20 KB + 16 B M10K,\nRaw/RLE Fallback)"]
    FSE --> PACK
    PACK --> OUT["DDR3 Burst Out\n(+0x19000 + k*24 KiB)"]
```

### 5.3 Measured Cyclone V Resource Utilization (`v1.9`, Quartus Prime Lite 17.0.2)

Actual post-fit results on **`5CSEBA6U23I7`** (MiSTer `sys/` shell + `chd_accel_dma` + 4× `zstd_lane` with `zstd_huf_enc` & `zstd_seq_fse` + DSP `flac_enc` LPC-12 + `sha1_stream` + `crc16_ccitt` + `status_video`):

| Resource | `chd_accel.rbf` (Standard, No SDRAM) | `chd_accel_sdram.rbf` (SDRAM Ultra) | Available (`5CSEBA6U23I7`) |
| :--- | :---: | :---: | :---: |
| **Logic (ALMs)** | **40,094 (96%)** | **40,189 (96%)** | 41,910 |
| **Embedded RAM (M10K Blocks)** | **488 (88%)** | **456 (82%)** | 553 |
| **DSP Blocks** | **65 (58%)** | **65 (58%)** | 112 |
| **`h2f_user0_clk` (100 MHz)** | **+0.239 ns** (`102.45 MHz`, `TNS = 0.000`) | **+0.068 ns** (`100.68 MHz`, `TNS = 0.000`) | 100.00 MHz target |
| **`pll_hdmi` (HDMI Scaler)** | **+0.333 ns** (`TNS = 0.000`) | **+0.204 ns** (`TNS = 0.000`) | Timing-clean |

### 5.4 Memory Architecture Split: HPS DDR3 vs. Optional FPGA SDRAM

| Memory | Role in `mister-chd-accel` | Why |
| :--- | :--- | :--- |
| **HPS DDR3 (320 KiB @ `0x3000_0000`)** | Mailbox registers, 4× 24 KiB lane input/output slots, 80 KiB SHA-1/CRC-16 buffer, 4.8 KiB 80×30 text VRAM | Directly accessible by ARM Linux (`mmap`) with 32-byte burst copies; FPGA masters it over `DDRAM_*` (`f2h_sdram1`) |
| **FPGA SDRAM (32/64/128 MB, `SDRAM_*` pins)** | **Unused (tri-stated `'Z'`) in `chd_accel.rbf`**; optionally holds **4 × 512 KiB (2 MiB)** of 64K×16-deep Zstd hash chains in `chd_accel_sdram.rbf` | Zero SDRAM required for default operation; isolated per-lane SDRAM banks unlock deep LZ77 chains on boards with SDRAM installed |

---

## 6. Hardware SHA-1 & CCITT CRC-16 Engine (`sha1_stream.sv` + `crc16_ccitt.sv`)

CHD v5 requires two SHA-1 digests plus per-hunk CCITT CRC-16 checksums:
1. **`rawsha1`**: SHA-1 of the raw uncompressed disc data (`logicalbytes` = total frames × 2,448 B, strictly in logical sector order).
2. **`sha1`**: Overall CHD SHA-1 combining `rawsha1` with all sorted `CHT2` metadata entries (computed by ARM at finalization — only a few hundred bytes).

**FPGA Streaming Implementation:**
- `sha1_stream.sv` implements a FIPS 180-4 64-byte block core running at 100 MHz alongside `crc16_ccitt.sv`.
- During **fused conversion** (`CMD_ZSTD_SHA_BATCH`), `chd_accel_dma.sv` streams raw 2,352-byte sector hunks in strict hunk order (`0..sha_count-1`), synthesizes the 96-byte zero subcodes per frame on the fly for both SHA-1 and per-hunk CRC-16, and simultaneously zeroes verified sync/ECC bytes as it loads the parallel Zstd lanes — eliminating redundant DDR3 copies.
- During **verification and extraction** (`CMD_SHA1_UPDATE` with `do_crc16 = 1`), ARM pipelines 4-hunk (up to 80 KiB) non-blocking batches into `+0x31000` so the FPGA computes full-disc `rawsha1` and 4× simultaneous per-hunk CRC-16 in hardware while both ARM Cortex-A9 cores decode the next macro-batch in parallel.
