# Performance & Compression Benchmarks (`mister-chd-accel`)

All measurements below were collected on real **Retro Remake SuperStationᵒⁿᵉ + SuperDock** hardware:
- **FPGA:** Intel Cyclone V SE (`5CSEBA6U23I7`, 100 MHz `h2f_user0_clk`)
- **CPU / Memory:** Dual-core ARM Cortex-A9 @ 800 MHz, 1 GB HPS DDR3, 128 MB FPGA BGA SDRAM
- **Storage & Settings:** USB SSD mounted at `/media/usb0`, 8-frame hunks (`18,816 B`), `cdzs` + `cdfl` codecs, full post-conversion `libchdr` read-back verification (`verify=ON`)

> **Benchmarking your own library:** Use the built-in non-destructive `--test` suite over SSH:
> ```bash
> /media/fat/Scripts/chd_converter.sh --test /media/usb0/games/PSX/Game
> /media/fat/Scripts/chd_converter.sh --test /media/usb0/games/PSX/Game --test-modes fast,high,ultra,archival,sw
> ```
> It extracts existing `.chd` files if needed, backs up originals via same-FS rename, runs each requested mode (auto-switching `chd_accel.rbf` and `chd_accel_sdram.rbf`), prints a Markdown summary table, and restores original files untouched on completion or interrupt.

---

## 1. Compression Modes Overview (`v1.9`)

| Mode | CLI Flag | Bitstream | Zstd Engine | FLAC / SHA-1 / CRC-16 | Typical Speed | Recommended Use |
| :--- | :--- | :--- | :--- | :--- | :---: | :--- |
| **Fast** | `--fast` | `chd_accel.rbf` *(no SDRAM)* | 4-lane FPGA Fast (greedy, predef FSE) | FPGA HW LPC-12 + SHA-1/CRC-16 | `7.1–9.1 MiB/s` | Fastest bulk rips/conversions |
| **High** *(default)* | `--high` | `chd_accel.rbf` *(no SDRAM)* | 4-lane FPGA High (Custom/RLE FSE + Huffman + 2-step lazy + backward ext) | FPGA HW LPC-12 + SHA-1/CRC-16 | `7.3–10.0 MiB/s` | **Recommended for almost all discs** — captures virtually all FPGA compression gains with no SDRAM required |
| **Ultra (SDRAM)** | `--ultra` | `chd_accel_sdram.rbf` *(auto-load + BIST)* | 4-lane FPGA High + **64K × 16-deep SDRAM chains** | FPGA HW LPC-12 + SHA-1/CRC-16 | `3.1–6.6 MiB/s` | Marginal (`~0.01–0.05%`) size gain over `--high` in 18.8 KiB hunks; experimental/optional |
| **Hybrid** | `--hybrid --level N` | `chd_accel.rbf` *(no SDRAM)* | Dual-core ARM NEON `libzstd` (`L1..L19`) | Overlapped FPGA HW LPC-12 + SHA-1/CRC-16 | `0.9–7.0 MiB/s` | Custom `libzstd` level with FPGA audio/hash offload |
| **Archival** | `--archival` | `chd_accel.rbf` *(no SDRAM)* | Dual-core ARM NEON `libzstd` `L12` | Overlapped FPGA HW LPC-12 + SHA-1/CRC-16 | `3.6–5.3 MiB/s` | Software `L12` compression with full FPGA FLAC/SHA-1 acceleration |
| **Max** | `--max` | `chd_accel.rbf` *(no SDRAM)* | Dual-core ARM NEON `libzstd` `L19` | Overlapped FPGA HW LPC-12 + SHA-1/CRC-16 | `0.9–2.2 MiB/s` | Maximum Zstd density (slowest) |
| **ARM Software** | `--sw` | None *(CPU-only)* | Dual-core ARM NEON `libzstd` (`L6`) | ARM NEON `libFLAC` + ARM SHA-1 | `3.1–4.4 MiB/s` | Software fallback without FPGA offload |

---

## 2. Consolidated Benchmarks by Disc Workload

Results are grouped into four uniform 6-mode workload buckets (**11 real discs, ~7.6 GiB raw**, plus 1 supplementary single-track disc noted in Bucket A) spanning single-track data discs, mixed-mode Redbook audio discs, and multi-game high-track-count batches.

### Bucket A — Data-Only Discs (High Compressibility, 100% `cdzs`)

- **Workload:** 2 single-track Mode 2/2352 data discs (`1,390.65 MiB` raw total; `74,460` `cdzs` hunks, `0` audio tracks; ~50% compressed ratio).
- **Focus:** Complete 6-mode sweep on highly compressible single-track data discs.

| Mode | Output Size | Ratio | vs. `--sw` | Conv Speed | Conv Time | Verify Time | Wall Time |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `--sw` (ARM `L6`) | `695.86 MiB` | `50.0%` | baseline | `3.14 MiB/s` | `442.4s` | `128.6s` | `580.1s` |
| `--fast` | `791.16 MiB` | `56.9%` | `+95.30 MiB` | `9.06 MiB/s` | `153.6s` | `61.9s` | `225.0s` |
| **`--high`** *(default)* | **`697.22 MiB`** | **`50.1%`** | **`+1.36 MiB`** | **`9.38 MiB/s`** | **`148.3s`** | **`78.9s`** | **`236.2s`** |
| `--ultra` (`SDRAM-64K`) | `696.52 MiB` | `50.1%` | `+0.66 MiB` | `3.55 MiB/s` | `391.9s` | `78.4s` | `478.6s` |
| `--archival` (Hybrid `L12`) | `694.69 MiB` | `50.0%` | `-1.17 MiB` | `2.86 MiB/s` | `485.7s` | `66.9s` | `561.3s` |
| `--max` (Hybrid `L19`) | `685.14 MiB` | `49.3%` | `-10.72 MiB` | `0.71 MiB/s` | `1,951.6s` | `76.1s` | `2,041.6s` |

- **`--high` vs. `--sw`:** **`2.99×` faster conversion** and **`2.46×` faster wall time**, landing within `1.36 MiB` (`0.10%` of raw) of ARM `libzstd L6`. (An additional 521 MiB single-track data disc at `43.8%` ratio peaked at **`10.03 MiB/s`** on `--high`, `3.08×` faster than `--sw`.)
- **`--high` vs. `--fast`:** **`-93.94 MiB` smaller** and **faster to convert** (`148.3s` vs. `153.6s`) because writing `94 MiB` less to USB cut Disk Write stalls from `44.9s` to `13.8s`.
- **`--archival` (`Hybrid L12`) vs. `--sw`:** Finished **`18.8s` faster end-to-end (`561.3s` vs. `580.1s` wall)** even on 100% data discs while producing `-1.17 MiB` smaller output, thanks to FPGA HW SHA-1/CRC-16 offload during both conversion and verification (`66.9s` vs. `128.6s` verify).
- **`--max` (`Hybrid L19`):** Shaved `-12.08 MiB` (`-0.87%` of raw) below `--high` via `libzstd` optimal parsing, at `13.2×` slower conversion (`32m 32s` vs. `2m 28s`).

---

### Bucket B — Data-Only Discs (Pre-Compressed Media / FMV / ADPCM Heavy, 100% `cdzs`)

- **Workload:** 2 single-track Mode 2/2352 data discs (`1,466.87 MiB` raw total; `78,540` `cdzs` hunks, `0` audio tracks; ~63% compressed ratio dominated by pre-compressed audio/video streams).
- **Focus:** Complete 6-mode sweep on media-heavy single-track data discs.

| Mode | Output Size | Ratio | vs. `--sw` | Conv Speed | Conv Time | Verify Time | Wall Time |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `--sw` (ARM `L6`) | `921.13 MiB` | `62.8%` | baseline | `3.37 MiB/s` | `435.2s` | `148.5s` | `593.8s` |
| `--fast` | `1,004.60 MiB` | `68.5%` | `+83.47 MiB` | `8.20 MiB/s` | `178.9s` | `66.9s` | `256.0s` |
| **`--high`** *(default)* | **`920.51 MiB`** | **`62.8%`** | **`-0.62 MiB`** | **`8.54 MiB/s`** | **`171.7s`** | **`89.2s`** | **`272.8s`** |
| `--ultra` (`SDRAM-64K`) | `920.28 MiB` | `62.7%` | `-0.85 MiB` | `3.09 MiB/s` | `475.5s` | `90.3s` | `577.3s` |
| `--archival` (Hybrid `L12`) | `920.67 MiB` | `62.8%` | `-0.46 MiB` | `3.56 MiB/s` | `412.5s` | `89.4s` | `514.1s` |
| `--max` (Hybrid `L19`) | `919.62 MiB` | `62.7%` | `-1.51 MiB` | `0.90 MiB/s` | `1,623.6s` | `90.7s` | `1,729.2s` |

- **`--high` beat BOTH ARM `--sw` (`L6`) and Hybrid `--archival` (`L12`) in output size** (`920.51` vs. `921.13` and `920.67 MiB`) while converting **`2.53×` faster than `--sw`** (`2.18×` faster wall time) and **`2.40×` faster than `--archival`**.
- **`--high` vs. `--fast`:** **`-84.09 MiB` smaller** and **faster to convert** (`171.7s` vs. `178.9s`) because writing `84 MiB` less cut Disk Write stalls from `63.5s` to `18.2s`.
- Compared to `libzstd L19` (`--max`), `--high` landed within **`0.89 MiB` (`0.06%` of raw) across 1.47 GiB** while converting **`9.46×` faster** (`2m 52s` vs. `27m 04s`).
- In Hybrid modes, asynchronous FPGA SHA-1/CRC-16 overlaps behind dual-core ARM Zstd, hiding `>99%` of hashing latency (`0.12–0.15s` measured wait across `1.47 GiB`).

---

### Bucket C — Mixed-Mode Redbook CDDA Audio-Heavy Discs (15–24 Tracks, ~81% `cdfl`)

- **Workload:** 3 multi-track mixed-mode discs (`1,747.55 MiB` raw total; `93,569` hunks: `16,340` `cdzs`, `75,914` `cdfl`, `1,315` dedup `self`; `1` data track + `14–23` uncompressed 44.1 kHz 16-bit stereo PCM audio tracks per disc).
- **Focus:** Complete 6-mode sweep on Redbook CDDA-dominated discs across three CD-based consoles.

| Mode | Output Size | Ratio | vs. `--sw` | Conv Speed | Conv Time | Verify Time | Wall Time |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `--sw` (ARM `libFLAC` + `L6`) | `1,057.58 MiB` | `60.5%` | baseline | `4.34 MiB/s` | `402.7s` | `218.1s` | `633.0s` |
| `--fast` | `1,044.92 MiB` | `59.8%` | `-12.66 MiB` | `7.71 MiB/s` | `226.6s` | `144.4s` | `386.6s` |
| **`--high`** *(default)* | **`1,021.62 MiB`** | **`58.5%`** | **`-35.96 MiB`** | **`7.90 MiB/s`** | **`221.3s`** | **`174.1s`** | **`414.0s`** |
| `--ultra` (`SDRAM-64K`) | `1,021.21 MiB` | `58.4%` | `-36.37 MiB` | `6.23 MiB/s` | `280.5s` | `172.9s` | `465.1s` |
| `--archival` (Hybrid `L12`) | `1,020.25 MiB` | `58.4%` | `-37.33 MiB` | `5.74 MiB/s` | `304.5s` | `172.1s` | `488.6s` |
| `--max` (Hybrid `L19`) | `1,017.51 MiB` | `58.2%` | `-40.07 MiB` | `2.58 MiB/s` | `677.8s` | `172.1s` | `862.4s` |

- **Smaller *and* faster than software:** Because ARM `--sw` uses fast FIXED predictors in `libFLAC` to maintain reasonable CPU speed, the FPGA's **22-DSP Welch-windowed Levinson-Durbin LPC-12** encoder achieved **`-35.96 MiB` smaller output** (`~7–15 MiB` saved per disc) while converting **`1.82×` faster** (`1.53×` faster wall time, `0.00s` ARM FLAC CPU time).
- **`--high` vs. `--fast`:** **`-23.30 MiB` smaller** and **faster to convert** (`221.3s` vs. `226.6s`).
- **`--archival` (`Hybrid L12`) vs. `--sw`:** **`-37.33 MiB` smaller** while still finishing **`144.4s` faster (`1.30×` faster wall time)** than pure ARM `--sw`.
- **Re-compressing legacy FIXED-predictor `.chd` archives:** On the 2 discs that started from pre-`v1.9` `.chd` archives (`1,173.45 MiB` raw, `21–24` tracks each), `v1.9 --high` reduced existing `.chd` files from `747.57 MiB` to **`698.16 MiB` (`-49.41 MiB`, `-6.6%` smaller)**.

---

### Bucket D — Multi-Game High-Track-Count Batch (32–48 Tracks/Disc, Full 6-Mode Sweep)

- **Workload:** 4-disc recursive batch (`2,961.47 MiB` raw; `158,566` hunks: `23,331` `cdzs`, `117,585` `cdfl`, `17,650` dedup `self`), combining uncompressed 2D sprite/tile/code data tracks with 30–47 Redbook CDDA tracks per disc.
- **Focus:** End-to-end comparison across all 6 modes on a realistic multi-disc library folder.

| Mode | Output Size | Ratio | vs. `--sw` | Conv Speed | Conv Time | Verify Time | Wall Time |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `--sw` (ARM `libFLAC` + `L6`) | `1,284.91 MiB` | `43.4%` | baseline | `4.37 MiB/s` | `678.0s` | `333.9s` | `1,028.9s` |
| `--fast` | `1,272.74 MiB` | `43.0%` | `-12.17 MiB` | `7.15 MiB/s` | `414.1s` | `250.6s` | `681.0s` |
| **`--high`** *(default)* | **`1,233.58 MiB`** | **`41.7%`** | **`-51.33 MiB`** | **`7.34 MiB/s`** | **`403.4s`** | **`261.5s`** | **`681.2s`** |
| `--ultra` (`SDRAM-64K`) | `1,233.17 MiB` | `41.6%` | `-51.74 MiB` | `6.04 MiB/s` | `490.1s` | `261.7s` | `768.2s` |
| `--archival` (Hybrid `L12`) | `1,230.55 MiB` | `41.6%` | `-54.36 MiB` | `5.33 MiB/s` | `555.8s` | `264.3s` | `836.9s` |
| `--max` (Hybrid `L19`) | `1,227.08 MiB` | `41.4%` | `-57.83 MiB` | `2.15 MiB/s` | `1,379.2s` | `265.1s` | `1,664.1s` |

- **`--high` vs. `--sw`:** **`-51.33 MiB` smaller** and **`1.68×` faster conversion** (`5m 48s` saved in wall time), while landing within `6.50 MiB` (`0.22%` of raw) of `--max` (`L19`) at **`3.42×` the speed** (`6m 43s` vs. `22m 59s`).
- **`--archival` (Hybrid `L12`) vs. `--sw`:** Both **`-54.36 MiB` smaller AND `1.22×` faster** (`836.9s` vs. `1,028.9s` wall) because the FPGA handled all `117,585` FLAC LPC-12 audio hunks and SHA-1/CRC-16 checks while dual-core ARM only ran `libzstd L12` on the `23,331` data hunks.

---

## 3. Per-Stage Hardware Speedups & Extraction Throughput

Measured across the workloads above comparing **Cyclone V FPGA `v1.9 --high`** against **Dual-Core ARM `--sw`**:

| Pipeline Stage | FPGA `v1.9 --high` vs. ARM `--sw` | Notes |
| :--- | :---: | :--- |
| **Zstd Data Compression (`cdzs`)** | **`4.05× – 4.36×` faster** | 4 parallel hardware Zstd lanes; `0.00s` ARM Zstd CPU time |
| **FLAC Audio Compression (`cdfl`)** | **`1.72× – 1.76×` faster** *and* **`~2–4%` smaller** | 22-DSP Welch-windowed LPC-12 (`~14 MiB/s` PCM ≈ `~84×` real-time CDDA) |
| **SHA-1 + 4× CRC-16 Hashing** | **`4.69× – 4.98×` faster** | Fused inside Zstd pipeline (`0.00s` extra wait on data hunks) |
| **Full `libchdr` Read-Back Verify** | **`1.29× – 1.79×` faster** | Dual-core ARM NEON decode + FPGA HW SHA-1/CRC-16 |
| **In-Place CHD Extraction (`--extract`)** | **`7.00 – 7.51 MiB/s` out** | Data-only extraction is USB write-bound (`~66%` Disk Write); audio-heavy extraction is ARM decode-bound (`~51%` ARM Decode) |

---

## 4. What the Data Shows: Choosing a Mode

- **`--high` (default, no SDRAM required) is the clear sweet spot across every disc type tested:**
  - In **all 4 buckets**, `--high` beat `--fast` in **both output size (`-23.3` to `-93.9 MiB` smaller) AND conversion speed** (`7.3–9.4` vs. `7.1–9.1 MiB/s`) because writing less data to USB reduced disk write stalls.
  - Compared to pure ARM `--sw`, `--high` was **`1.7×–3.0×` faster**, matched or beat `libzstd L6` on data-only discs, and beat `--sw` by **`-7` to `-15 MiB` per disc** on Redbook CDDA audio discs thanks to 22-DSP hardware FLAC LPC-12.
- **`--ultra` (`chd_accel_sdram.rbf`) only yields a marginal reduction (`~0.01%–0.05%` of raw size, or `~0.1–0.3 MiB` per disc) over `--high` across all tested workloads** while converting `1.2×–2.8×` slower:
  - Because each 8-frame CD hunk is only `18,816 B`, `--high`'s on-chip `2,048 × 2`-way hash table + 2-step lazy matching + backward extension already finds almost all useful matches within a hunk, leaving very little headroom for deeper `64K × 16` SDRAM hash chains regardless of disc type.
  - Most users should stick with **`--high`** (standard `chd_accel.rbf`, no SDRAM needed).
- **`--archival` (`Hybrid L12`) and `--max` (`Hybrid L19`) are for archival size over speed:**
  - Across every tested workload, **`--archival` (`L12`) finished faster end-to-end (wall time) than pure ARM `--sw` (`L6`)** while producing smaller files, because the FPGA offloaded all SHA-1/CRC-16 and FLAC LPC-12 work.
  - **`--max` (`L19`)** delivered the largest savings on highly compressible data-only discs (`-12.08 MiB` / `-0.87%` of raw below `--high` across `1.39 GiB`, at `13.2×` slower conversion), while saving `0.06%–0.22%` on media-heavy and audio-heavy discs.

---

## 5. Cyclone V (`5CSEBA6U23I7`) Post-Fit Resource & Timing Summary (`v1.9`)

| Metric | `chd_accel.rbf` (Standard, No SDRAM) | `chd_accel_sdram.rbf` (SDRAM Ultra) |
| :--- | :---: | :---: |
| **Logic (ALMs)** | `40,094 / 41,910` (`96%`) | `41,155 / 41,910` (`98%`) |
| **M10K RAM Blocks** | `488 / 553` (`88%`) | `456 / 553` (`82%`) |
| **DSP Blocks** | `65 / 112` (`58%`) | `65 / 112` (`58%`) |
| **`h2f_user0_clk` (100 MHz)** | **`+0.239 ns`** (`102.45 MHz`, `TNS = 0.000`) | **`+0.143 ns`** (`101.45 MHz`, `TNS = 0.000`) |
| **`pll_hdmi` (HDMI Scaler)** | **`+0.333 ns`** (`TNS = 0.000`) | **`+0.239 ns`** (`TNS = 0.000`) |
