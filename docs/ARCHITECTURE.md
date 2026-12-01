# System & FPGA Architecture (`mister-chd-accel`)

## 1. Platform Constraints: SuperStationᵒⁿᵉ (Cyclone V SE + 128 MB FPGA SDRAM)

This project targets the **Retro Remake SuperStationᵒⁿᵉ** and remains compatible with **any standard DE10-Nano / MiSTer Pi board (with or without an SDRAM module installed)**, built around the **Intel Cyclone V SE `5CSEBA6U23I7`** SoC:

> **Current SDRAM Status (`v1.8`):** The shipped FPGA core (`chd_accel.rbf`) does **not** require an external SDRAM module — all `SDRAM_*` pins are currently tri-stated (`'Z'`), and all 4 Zstd lanes (including Huffman literal encoders), hardware FLAC, and streaming SHA-1/CRC-16 run purely on on-chip Cyclone V M10K BRAM (`484 / 553` blocks) plus the shared 1 GB HPS DDR3 (`0x3000_0000`). The SDRAM notes below reflect hardware capability available for optional future deep hash-chain offload.

| Resource | Available on SuperStationᵒⁿᵉ | Notes |
| :--- | :--- | :--- |
| **Logic Elements (LEs)** | ~110,000 (~41,910 ALMs) | Shared with MiSTer `sys/` HDMI/analog framebuffer shell |
| **Embedded RAM (M10K)** | 553 blocks (5,530 Kbits / ~691 KB) | Fast on-chip BRAM for active LZ77 windows & low-latency FIFOs |
| **MLAB (Distributed RAM)** | ~621 Kbits | Good for small FIFOs, FSE tables, and pipeline stages |
| **Variable-Precision DSPs** | 112 blocks | Useful for hashing/multiplies if needed |
| **FPGA-Local SDRAM** | **128 MB built-in BGA SDRAM** (16-bit, up to ~133–143 MHz, ~266–286 MB/s peak) | **Guaranteed on every SuperStationᵒⁿᵉ!** Zero ARM/HDMI bus contention; ideal for offloading large scratch buffers, deeper hash tables, and MicroSD write-burst staging |
| **HPS CPU** | Dual-core ARM Cortex-A9 @ 800 MHz | Runs MiSTer Linux (ARMv7 hard-float) |
| **HPS DDR3** | 1 GB DDR3-800 (shared) | Accessible by FPGA at high speed via `f2h_sdram` AXI ports for zero-copy ARM↔FPGA I/O |
| **Video Output** | HDMI + 24-bit ADV7125 Analog DAC (VGA/DIN10/Component/Composite) | **Critical:** Both HDMI and analog DAC are driven by the **FPGA**, so our `.rbf` must retain the MiSTer `sys/` framebuffer passthrough |
| **Networking** | Built-in Wi-Fi + Ethernet | Enables direct `./scripts/build.sh deploy <ip>` over SSH |

---

## 2. Why a MiSTer Script + Custom `.rbf` (with `sys/` Framebuffer)

Standard MiSTer `.rbf` cores cannot directly traverse directories, create new `.chd` files, or delete `.bin`/`.cue` files on `/media/fat` or `/media/usb*`—those operations live on the ARM Linux side (HPS).

Conversely, the DE10-Nano's HDMI transmitter (ADV7513) is physically wired to the **FPGA**, not the ARM HPS. When you open MiSTer's **Scripts** menu, `Main_MiSTer` suspends its OSD and displays the Linux framebuffer (`/dev/fb0` / `/dev/tty1`) through the currently loaded `menu.rbf` core's `sys/` video pipeline.

Therefore, the system uses a **hybrid co-design**:

```mermaid
flowchart LR
    subgraph HPS["ARM Cortex-A9 (MiSTer Linux)"]
        TUI["Scripts TUI\n(Controller + Keyboard\non /dev/fb0)"]
        FS["CUE/BIN Scanner\n& Safe Deleter"]
        MUX["CHD v5 Muxer\n+ Subcode Zlib\n+ Optional FLAC (cdfl)"]
        DRV["Accelerator Driver\n(/dev/mem LW-AXI +\nCMA/Reserved DDR3)"]
    end

    subgraph DDR["Shared HPS DDR3 (1 GB)"]
        RING["Descriptor Ring +\nHost I/O Hunk Buffers"]
    end

    subgraph SDRAM["Built-In FPGA SDRAM (128 MB)"]
        STG["Offloaded Lane Scratch /\nDeep Hash & Burst Staging"]
    end

    subgraph FPGA["Cyclone V FPGA (chd_accel.rbf)"]
        SYS["Minimal MiSTer sys/\n(HDMI + Analog FB\nfb_en = 1)"]
        CSR["CSR Regs\n(lwhps2fpga)"]
        DMA["Scatter-Gather DMA\n(f2h_sdram 64/128-bit)"]
        SDRCTRL["SDRAM Controller\n(16-bit @ 133 MHz)"]
        SHA["Streaming SHA-1\nHardware Engine"]
        Z0["Zstd Lane 0"]
        Z1["Zstd Lane 1"]
        Z2["Zstd Lane 2..N"]
    end

    TUI --> FS --> MUX --> DRV
    DRV <-->|"Registers / IRQ"| CSR
    DRV <-->|"Zero-Copy Buffers"| RING
    RING <-->|"f2h_sdram AXI"| DMA
    DMA --> SHA
    DMA <--> Z0
    DMA <--> Z1
    DMA <--> Z2
    Z0 <--> SDRCTRL
    Z1 <--> SDRCTRL
    Z2 <--> SDRCTRL
    SDRCTRL <-->|"Dedicated 16-bit Bus"| STG
    TUI -.->|"Linux /dev/fb0"| SYS
```

### Bitstream Lifecycle (Script Entry & Exit)

1. User launches **`chd_converter.sh`** from MiSTer's **Scripts** menu.
2. The script displays a brief startup status, then invokes the ARM binary (`mister-chd-accel`), which:
   - Loads `chd_accel.rbf` into the FPGA (following MiSTer's `Main_MiSTer` `fpga_load_rbf` bridge-teardown/re-enable sequence, or via `/sys/class/fpga_manager/fpga0`).
   - Because `chd_accel.rbf` keeps the minimal MiSTer `sys/` Linux framebuffer (`fb_en = 1`, `ascal` disabled or passthrough), **HDMI immediately resumes showing `/dev/fb0`** so the TUI remains visible on TV/monitor.
   - Maps the Lightweight HPS-to-FPGA bridge (`0xFF200000`) for control/status registers and allocates contiguous DMA buffers in HPS DDR3 (using a reserved high-memory window, e.g., the top 32–64 MB above Linux or CMA/udmabuf, coordinated safely with MiSTer's kernel `mem=` bootargs—see Section 4).
3. User picks target folder, recursive toggle, audio codec (`cdfl` FLAC vs `cdzs` Zstd), hunk size (4 or 8 frames), and "Delete originals on verified success".
4. On exit (or `SIGINT`/`SIGTERM` via a `trap` handler), the script cleanly quiesces the DMA engine and reloads `/media/fat/menu.rbf` so MiSTer returns seamlessly to its normal menu.

---

## 3. Hardware/Software Work Partition

A critical engineering rule for `chdman createcd` is **not wasting FPGA gates on low-CPU control logic**:

| Task | Owner | Rationale |
| :--- | :--- | :--- |
| Recursive folder scan, `.cue` parsing, multi-track `.bin` mapping | **ARM (HPS)** | Complex string/filesystem logic; negligible CPU cost |
| CD frame assembly (2352-byte sector + 96-byte subcode, ECC/sync strip) | **ARM (HPS)** (or lightweight FPGA pre-filter) | Simple memcpy/table work; easy to verify against `chdman` |
| **Zstd block compression (`cdzs` main data)** | **FPGA (Parallel Lanes)** | Highest CPU hotspot (~70–85% of conversion time) |
| **Subcode compression (96 B × frames, Zlib)** | **ARM (HPS)** | Tiny payload (384–768 B/hunk, usually all zeros → compresses in microseconds) |
| **CD Audio FLAC (`cdfl`)** (when selected) | **ARM (2× Cortex-A9 NEON)** | Runs concurrently on ARM cores while FPGA compresses data hunks; keeps FPGA BRAM free for more Zstd lanes |
| **CD Audio Zstd (`cdzs`)** (when selected) | **FPGA (Parallel Lanes)** | Byte-swapped PCM streamed straight into the same Zstd lanes |
| **SHA-1 (`rawsha1` + `sha1`)** | **FPGA (Streaming SHA-1)** | Eliminates ARM memory-bandwidth + CPU hashing overhead (~10–15% speedup) |
| **CHD v5 header, hunk map, metadata (`CHT2`), verify & safe delete** | **ARM (HPS)** | Needs POSIX filesystem semantics (`fsync`, atomic `rename`, `unlink`) |

---

## 4. HPS-to-FPGA Interface & DMA Memory Map

### 4.1 Control Plane: Lightweight HPS-to-FPGA Bridge (`lwhps2fpga`)
Base address on Cyclone V HPS: `0xFF20_0000` (mapped via `/dev/mem` or a small UIO driver).

Suggested register block (offset `0x0000_0000` – `0x0000_03FF`):

| Offset | Register | Access | Description |
| :--- | :--- | :--- | :--- |
| `0x00` | `MAGIC_VER` | R | Fixed signature `0x4348445A` (`"CHDZ"`) + version + `NUM_LANES` |
| `0x04` | `CTRL` | R/W | `[0]` Enable, `[1]` Soft Reset, `[2]` IRQ Enable, `[3]` SHA-1 Enable |
| `0x08` | `STATUS` | R | Lane busy bitmask, DMA error flags, ring occupancy |
| `0x10` | `DESC_RING_BASE` | R/W | Physical DDR3 address of descriptor ring (64-byte aligned) |
| `0x14` | `DESC_RING_SIZE` | R/W | Ring depth (power of 2, e.g., 64 descriptors) |
| `0x18` | `DESC_TAIL` | R/W | Producer pointer written by ARM when queuing hunks |
| `0x1C` | `DESC_HEAD` | R | Consumer pointer updated by FPGA on hunk completion |
| `0x20..0x34` | `SHA1_DIGEST[0..4]` | R | Live / finalized 160-bit SHA-1 digest (5 × 32-bit words) |
| `0x38` | `SHA1_CTRL` | W | `[0]` Init new SHA-1 stream, `[1]` Finalize with total bit length |
| `0x40..0x44` | `SHA1_LEN_LO/HI` | R/W | Total hashed byte/bit count for hardware SHA-1 padding |
| `0x50` | `PERF_CYCLES` | R | Free-running cycle counter for throughput benchmarking |

### 4.2 Data Plane: FPGA-to-HPS SDRAM Bridge (`f2h_sdram`)
Instead of pushing data byte-by-byte through the slow LW bridge (~10–20 MB/s), the FPGA acts as a **bus master** on `f2h_sdram0` (64-bit or 128-bit Avalon-MM / AXI port running at 100–133 MHz):
- **MiSTer DDR3 Convention**: MiSTer's Linux kernel reserves upper DDR3 memory (`0x2000_0000`–`0x3FFF_FFFF`, 512 MB) outside the Linux kernel heap specifically for FPGA cores (`DDRAM` in `sys_top.sv`!).
- This is a massive advantage: **we do not need a custom Linux kernel module or CMA patch**! The ARM user-space binary can `mmap()` a slice of the MiSTer-reserved DDR3 region (e.g., `0x3000_0000`, 32 MB) with `O_SYNC` (or cache-flushed bounce buffers), write up to 1,000+ uncompressed hunks into ring slots, and ring `DESC_TAIL`.
- **Descriptor Format (32 bytes each)**:
  - `src_addr` (32-bit physical DDR3 address of raw hunk data, e.g. `8 * 2352 = 18,816 B`)
  - `dst_addr` (32-bit physical DDR3 address for compressed Zstd frame output, max `20,480 B`)
  - `src_len` (16-bit input length) | `flags` (16-bit: `cd_ecc_strip`, `audio_byteswap`, `feed_sha1`, `zstd_compress`)
  - `dst_len` (16-bit written by FPGA) | `status` (16-bit: `DONE`, `INCOMPRESSIBLE_RAW`, `ERR`)
  - `hunk_id` (32-bit sequence tag for out-of-order multi-lane completion)
  - `crc_or_reserved` (12 bytes padding/alignment)

---

## 5. Parallel Fast-Zstd FPGA Engine Microarchitecture

### 5.1 Why "Fast-Zstd" (Levels 1–3 Equivalent) Fits Cyclone V
Full software Zstd (RFC 8878) supports dynamic FSE tables, Huffman-compressed literals, repeat offsets, and multi-MB windows. Implementing *every* optional Zstd mode in hardware consumes enormous BRAM and LUTs.

Fortunately, **RFC 8878 explicitly supports compliant, fast-to-encode Zstd frames** that decompress at full speed in standard `libchdr` / `zstd` / `chdman`:
- **Single-block or multi-block frame** (a CD hunk is only **9,408 B** for 4 frames or **18,816 B** for 8 frames — which fits inside **a single Zstd block** since max Zstd block size is 128 KB!).
- **Window Size**: Because each CHD hunk is compressed **independently** (for random-access seeking), the LZ77 dictionary window never exceeds the hunk size (**≤ 32 KB**)! That eliminates megabyte-scale history buffers!
- **Predefined FSE Tables** (`Sequences_Section` compression mode = `Predefined_Mode`, value `0`): RFC 8878 defines built-in static FSE probability tables for Literal Lengths (`LL`), Match Lengths (`ML`), and Offsets (`OF`). Using predefined FSE tables avoids building histograms and normalizing dynamic FSE distributions per hunk while still achieving strong compression ratios (comparable to Zstd level 1–2).
- **Phase-2 Optional Upgrade (Dynamic Huffman Literals)**: Phase 1 outputs `Raw_Literals_Block` (or `RLE_Literals_Block` for all-zero sectors) + Predefined FSE sequences. Once functional, a lightweight 8-bit static/semi-dynamic Huffman literal encoder can be added to gain another ~5–10% compression ratio.

### 5.2 Per-Lane Pipeline Stages (Target Clock: 100–125 MHz)

```mermaid
flowchart LR
    IN["DMA Burst In\n(64-bit -> 1 B/clk\nor 4 B/clk)"] --> WIN["History RAM\n(32 KB M10K\nDual-Port)"]
    IN --> HASH["4-Byte Hash\n(Knuth mult /\nXOR-shift)"]
    HASH --> HT["Hash Table\n(4K x 16b M10K\nDirect or 2-Way)"]
    HT --> MATCH["Match Verifier\n(Min match = 3/4 B,\nRepeat-Offset Cache)"]
    WIN --> MATCH
    MATCH --> LIT["Literal FIFO\n(M10K, up to 20 KB)"]
    MATCH --> SEQ["Sequence FIFO\n(LL, ML, OF tuples)"]
    SEQ --> FSE["Reverse-Order\nPredefined FSE\nBitstream Encoder"]
    LIT --> PACK["Zstd Frame Packer\n(Magic + Header +\nBlock Header +\nLit + Seq)"]
    FSE --> PACK
    PACK --> OUT["DMA Burst Out\nto DDR3"]
```

**Important RFC 8878 Hardware Detail — Reverse Sequence Encoding:**
In Zstandard, the FSE sequence bitstream is decoded **backwards** (from the end of the bitstream to the start), which means the encoder must consume sequences in **reverse order** (last sequence first) and pack bits forward into a buffer, then emit the final bytes in reverse (or write the output buffer from high address down to low address).
- Because a single 18,816 B CD hunk generates at most ~4,700 sequences (worst case 1 sequence per 4 bytes), storing all `(LL, ML, OF)` tuples in a small per-lane M10K LIFO stack (`4096 × 48-bit` ≈ 192 Kbits) lets the FSE encoder pop them cleanly in reverse order with zero stalls!

### 5.3 Cyclone V Resource Budget Estimate

| Module | ALMs (of 41,910) | M10K Blocks (of 553) | Notes |
| :--- | :---: | :---: | :--- |
| **MiSTer `sys/` shell (HDMI + `fb_en`, no audio/OSD scaler)** | ~5,500 | ~65 | Can be stripped down further by disabling `ascal` polyphase filters |
| **DMA Arbiter + `f2h_sdram` + LW-AXI CSR** | ~1,800 | ~24 | Dual read/write burst FIFOs |
| **Streaming SHA-1 Engine** | ~950 | ~4 | 80-round iterative or 2x unrolled (~40–80 cycles per 64-byte block → ~80–160 MB/s @ 100 MHz) |
| **1× Fast-Zstd Lane** (32 KB window + 4K hash table + 20 KB Lit FIFO + 4K Seq LIFO + FSE) | ~4,200 | ~92 | 32 KB (32 M10K) + 8 KB HT (8) + 20 KB Lit (20) + 24 KB Seq (24) + Out/FSE (8) |
| **4× Parallel Zstd Lanes (Total)** | **~25,050 (~60%)** | **~461 (~83%)** | **Sweet spot** for `5CSEBA6U23I7` with comfortable timing closure! |

> **Key Bottleneck Insight & Leveraging the SuperStationᵒⁿᵉ's 128 MB FPGA SDRAM:**
> M10K BRAM (not logic ALMs) is normally the limiting factor on Cyclone V:
> - **Pure-BRAM baseline (8-frame hunks, 18,816 B):** Each lane needs ~92 M10K blocks → **4 parallel lanes fit comfortably** (~83% BRAM).
> - **Pure-BRAM (4-frame hunks, 9,408 B):** Window and FIFOs halve (~52 M10K/lane) → **6 parallel lanes** fit.
> - **Using the SuperStationᵒⁿᵉ's 128 MB FPGA SDRAM:** Because every SuperStationᵒⁿᵉ has 128 MB of dedicated 16-bit BGA SDRAM (~266 MB/s sequential, zero contention with ARM or HDMI `/dev/fb0`), we have two compelling architectural wins:
>   1. **M10K Offload for More Lanes or Better Compression Ratio:** Offloading the large per-lane Literal FIFO (~20 KB) and/or Sequence LIFO (~24 KB) into banked FPGA SDRAM bursts cuts per-lane M10K usage nearly in half (~48 M10K/lane), freeing BRAM for either **5–6 parallel lanes** (for 8-frame hunks) OR a **Huffman literal encoder + 2-way/4-way hash chains** for stronger Zstd compression ratios!
>   2. **Decoupled Burst Staging & MicroSD Thrash Reduction:** When converting `.bin`/`.cue` → `.chd` in-place on the same MicroSD card, interleaved small reads and writes kill MicroSD performance. Keeping a deep **64–128 MB FPGA/DDR3 staging window** lets the ARM read a large contiguous chunk of `.bin` data, feed it rapidly through the FPGA, and flush compressed `.chd` output in large multi-megabyte sequential bursts!
> - **Throughput Estimate:** At 100 MHz and ~1 byte/cycle average per lane, 1 lane ≈ **80–100 MB/s**, so 2–4 parallel lanes ≈ **160–400 MB/s** of raw Zstd throughput — completely saturating MicroSD / USB storage I/O (~20–40 MB/s).

### 5.4 Memory Architecture Split: HPS DDR3 vs. 128 MB FPGA SDRAM

| Memory | Role in `mister-chd-accel` | Why |
| :--- | :--- | :--- |
| **HPS DDR3 (1 GB, `0x3000_0000` window)** | Host↔FPGA zero-copy descriptor ring, raw hunk input buffers, finalized CHD hunk output buffers | Directly accessible by ARM Linux (`mmap`) with zero extra copy; FPGA masters it over `f2h_sdram` |
| **FPGA BGA SDRAM (128 MB, `SDRAM_*` pins)** | **Currently unused in `v1.8`** (tri-stated `'Z'`; no SDRAM module required to run). Reserved for optional future deep hash-chain offload | 100% isolated from ARM Linux and HDMI `/dev/fb0` DDR3 traffic if enabled in a future revision |

---

## 6. Hardware SHA-1 Engine Design

CHD v5 requires two SHA-1 digests:
1. **`rawsha1`**: SHA-1 of the raw uncompressed disc data (all sectors, sequential).
2. **`sha1`**: SHA-1 of the compressed-equivalence logical stream: `rawsha1` combined with sorted metadata entries (`CHT2` track tags, etc.) per MAME's `chd_file::compute_overall_sha1()`.

**FPGA SHA-1 Architecture:**
- Standard FIPS 180-4 64-byte block core running at 100 MHz (1 round/cycle = 80 cycles/block = **80 MB/s**; 2 rounds/cycle = 40 cycles/block = **160 MB/s**).
- Note: Because Zstd lanes process hunks **in parallel (and potentially out of order)**, SHA-1 MUST hash hunks **strictly in logical sector order** (`hunk 0, 1, 2, ...`).
- Therefore, the DMA engine feeds the SHA-1 block directly from the **in-order input stream** as descriptors are dispatched (not on completion), ensuring exact sequential hashing with zero extra DDR3 reads!
- The ARM CPU only computes the final metadata SHA-1 combination (a few hundred bytes) at the very end of the disc.
