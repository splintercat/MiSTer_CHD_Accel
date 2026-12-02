# MiSTer FPGA Hardware-Accelerated CHD (`cdzs`) Converter

A utility for the **MiSTer FPGA** ecosystem — specifically targeting the **Retro Remake SuperStationᵒⁿᵉ + SuperDock** (Cyclone V SE `5CSEBA6U23I7` with 1 GB HPS DDR3, while remaining compatible with **any DE10-Nano / MiSTer Pi setup — no external SDRAM module is required** for the standard core, with an **optional SDRAM Ultra core** for deeper Zstd hash chains when SDRAM is installed) — that converts CD-ROM `.bin`/`.cue` and `.iso` images (single folder or recursive directory trees), rips physical discs directly from the **SuperDock optical drive** into **CHD v5** files equivalent to `chdman createcd`, and extracts `.chd` archives back to `.cue`/`.bin` or `.iso` using **Zstandard (`cdzs`)**, **FLAC LPC-12 (`cdfl`)**, and **SHA-1/CRC-16** hardware acceleration in the FPGA.

> **Disclosure — AI-Assisted Development:** The SystemVerilog RTL, ARM Linux host engine, scripts, and documentation in this project were developed with substantial AI assistance and iteratively tested, verified, and refined on real **SuperStationᵒⁿᵉ + SuperDock** hardware. Every hardware engine is checked against reference testbenches (`libzstd`, `dr_flac`, NIST SHA-1 / CCITT CRC-16), and every generated `.chd` is verified end-to-end via full `libchdr` read-back decompression + SHA-1 checking before committing (or deleting any source files when `--delete` is enabled).

## Installing From a Prebuilt Release Zip

If you downloaded a prebuilt `mister-chd-accel-v*.zip` release archive (no Docker or Quartus required):

1. **Extract the zip directly onto the root of your MiSTer SD card (`/media/fat/`).** This places:
   - `Scripts/chd_converter.sh`, `Scripts/chd_ripper.sh`, and `Scripts/.chd_accel/*`
   - `_Utility/chd_accel.rbf`
2. **Launch immediately** from **`Scripts -> chd_converter`**, **`Scripts -> chd_ripper`**, or over SSH.
3. *(Optional)* If you also want launching **`_Utility -> chd_accel`** directly from the Core Menu to auto-attach the interactive Neutral Home HDMI UI & Core OSD triggers, run once over SSH:
   ```bash
   /media/fat/Scripts/.chd_accel/chd_watcher.sh --install
   ```  

   :warning: `--install` will modify your `user-startup.sh`. It appends only without overwriting existing modifications, and can be cleanly uninstalled. It installs a watcher to help manage the core when the core is launched directly.



## Design Summary

| Aspect | Choice |
| :--- | :--- |
| **Target Hardware** | **SuperStationᵒⁿᵉ + SuperDock** (Cyclone V SE `5CSEBA6U23I7`, 1 GB HPS DDR3, HDMI + ADV7125 analog video, USB SSD + optical drive); compatible with **any DE10-Nano / MiSTer Pi** — **no external SDRAM module is required** (`chd_accel.rbf` uses only on-chip M10K BRAM + HPS DDR3), while systems with 32/64/128 MB SDRAM can optionally enable **`Ultra (SDRAM)`** (`chd_accel_sdram.rbf`, auto-loaded with hardware BIST fallback) |
| **Launch & UI** | Dual Cyclone V bitstreams (**`chd_accel.rbf`** standard + **`chd_accel_sdram.rbf`** optional SDRAM Ultra, auto-switched as needed) + **single ARM binary** powering: (1) MiSTer Scripts `chd_converter.sh` & `chd_ripper.sh` with native 80×30 FPGA HDMI/CRT TUI (Home, Ripper, Batch Converter, **CHD Extractor**), (2) direct `_Utility -> chd_accel` launch via optional `chd_watcher.sh` with 32-bit Core OSD **P1 (Rip)**, **P2 (Convert)**, & **P3 (Extract CHD)** sub-menus, and (3) SSH `--cli` / `--rip` / `--extract` modes (auto-restores `menu.rbf` on exit) |
| **FPGA Acceleration** | 4 parallel **Zstd** compression lanes with **Custom/RLE FSE sequences + Huffman literals + 2-step lazy matching + backward match extension** (plus optional **64K × 16-deep SDRAM hash chains** in `chd_accel_sdram.rbf`), **DSP-accelerated FLAC LPC-12 (`cdfl`)** encoder, and streaming **SHA-1 + 4× CRC-16** engine over 64-bit DDR3 burst DMA; unified 6-mode compression (**Fast**, **High**, **Ultra SDRAM**, **Hybrid L1–L19**, **Archival L12**, **Max L19**) plus `--sw` fallback |
| **CHD Extraction** | Fast dual-core ARM NEON + FPGA HW SHA-1/CRC-16 CHD v3–v5 extractor (`--extract` / TUI / Core OSD P3) supporting all codecs (`cdzs`/`cdfl`/`cdzl`/`cdlz`/etc.) directly into the same folder as each `.chd` file (mirroring compression) as **single `.bin`+`.cue`** (default), **split Redump per-track `.bin`+`.cue`**, or **2048B `.iso`** (auto-fallback to `.bin`+`.cue` on multi-track/audio), with FAT/exFAT-safe output name sanitization and optional verified `--delete-chd` |
| **CHD Codec Pipeline** | `cdzs` (CD Zstd) for data tracks; hardware-accelerated **FLAC (`cdfl`)** or **Zstd (`cdzs`)** for Redbook CD audio tracks (with fast reusable ARM `libFLAC` fallback) |
| **SuperDock Ripping** | Direct `/dev/sr0` → FPGA → `.chd` streaming (no temp `.bin`), console auto-ID (PSX, Saturn, MegaCD, TGFX16-CD, NeoGeo-CD, 3DO, CD-i) + Audio CD metadata (CD-Text, MusicBrainz DiscID/TOC, GnuDB → `AudioCD/Artist - Album`), online Redump lookup + local cache, per-game subfolder placement |
| **Safe Deletion** | Optional deletion of `.cue`/`.bin`/`.iso` files **only after** atomic write + full read-back CHD verification passes |
| **HDL & Simulation** | SystemVerilog / Verilog with **Verilator** + **Icarus Verilog** golden-vector testbenches against reference `zstd` / `chdman` |
| **Build Environment** | Self-contained **Docker** image (Intel Quartus Prime Lite **17.0.2**, Cyclone V support, ARMv7 `gnueabihf` cross-compiler, Verilator, Icarus Verilog) built and invoked from **Linux** (Debian, Ubuntu, Linux Mint, etc.) |

## Repository Layout

```text
mister-chd-accel/
├── LICENSE                          # GNU General Public License v3.0
├── THIRD_PARTY_LICENSES.txt         # Full third-party BSD/GPL/MIT attribution notices
├── README.md                        # This file
├── .gitmodules                      # Third-party git submodules (zstd, libchdr, flac)
├── Makefile                         # Unified targets invoked inside the Docker container
├── docker/
│   ├── Dockerfile                   # Self-contained Quartus 17.0.2 + ARM GCC + Verilator image
│   └── installers/
│       └── README.md                # Required Intel Quartus 17.0.2 installer files & instructions
├── docs/
│   ├── ARCHITECTURE.md              # Cyclone V hardware/software co-design, DMA, Zstd RTL & resource budget
│   ├── CHD_SPEC_AND_PIPELINE.md     # Exact CHD v5 / cdzs / cdfl / SHA-1 format & safe deletion rules
│   ├── HOST_TOOLS_LINUX.md          # Linux host setup (Debian/Ubuntu/Mint Docker, Quartus downloads, debug tools)
│   └── DEVELOPMENT_ROADMAP.md       # Phased milestones from passthrough .rbf to parallel Zstd hardware
├── scripts/
│   └── build.sh                     # Linux wrapper script for Docker build, FPGA compile, sim, ARM, deploy
├── fpga/                            # Quartus project (.qpf/.qsf), MiSTer sys/ wrapper, SystemVerilog RTL
├── sim/                             # Verilator / Icarus Verilog testbenches and golden vectors
└── sw/                              # ARM Linux C host engine, TUI, CUE/ISO parser, optical ripper, MiSTer scripts
    └── third_party/                 # Git submodules: zstd (v1.5.7), libchdr, flac (1.4.3)
```

## Quick Start (Debian / Ubuntu / Linux Mint)

1. **Clone the repository with its Git submodules** (`zstd`, `libchdr`, and `flac` under `sw/third_party/`):
   ```bash
   git clone --recurse-submodules <repo-url>
   cd mister-chd-accel
   ```
   If you already cloned the repository without `--recurse-submodules`, initialize and pull the submodules before building:
   ```bash
   git submodule update --init --recursive
   ```
2. **Install Docker on your Linux host**: Follow [docs/HOST_TOOLS_LINUX.md](docs/HOST_TOOLS_LINUX.md) to set up Docker Engine (Debian, Ubuntu, and Linux Mint instructions included).
3. **Download the 3 Intel Quartus Prime Lite 17.0.2 installers** into `docker/installers/`:
   - Sign in to your free Intel/Altera account at the [Quartus Prime Lite 17.0 for Linux Download Page](https://www.intel.com/content/www/us/en/software-kit/665980/quartus-prime-lite-edition-design-software-version-17-0-for-linux.html).
   - Once signed in, download these exact 3 files (~3.7 GB total) from the **Individual Files** and **Updates** tabs (or click the direct links below while signed in) and place them in `docker/installers/`:
     - **`QuartusLiteSetup-17.0.0.595-linux.run`** (~1.9 GB) — [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/QuartusLiteSetup-17.0.0.595-linux.run) (SHA-1: `99ccfb15962febceba64de2dc9b28c47e5a3b8df`)
     - **`cyclonev-17.0.0.595.qdz`** (~1.3 GB) — [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/cyclonev-17.0.0.595.qdz) (SHA-1: `2198dedb99866f38d43ff6c029d4bd668e2bbb59`)
     - **`QuartusSetup-17.0.2.602-linux.run`** (~460 MB) — [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std.2/602/update/QuartusSetup-17.0.2.602-linux.run) · [Alt link](https://download.altera.com/software/std/17.0/updates/2/unified/QuartusSetup-17.0.2.602-linux.run) (SHA-1: `cdc0389947ba6d3fb3206ac9840549c9fb38b093`)
   - Verify the downloaded files' SHA-1 checksums:
     ```bash
     ./scripts/build.sh verify-installers
     ```
4. **Build the Docker image**:
   ```bash
   ./scripts/build.sh image
   ```
5. **Verify the container toolchain**:
   ```bash
   ./scripts/build.sh check
   ```
6. **Run builds inside the container**:
   ```bash
   ./scripts/build.sh sim      # Run RTL simulations (Verilator / Icarus Verilog)
   ./scripts/build.sh arm      # Cross-compile the ARM Linux TUI & host engine and stage dist/
   ./scripts/build.sh fpga     # Compile the Cyclone V .rbf bitstream via Quartus 17.0.2 and stage dist/
   ./scripts/build.sh package  # Re-stage binaries, .rbf, and scripts into dist/ without recompiling
   ./scripts/build.sh all      # Build everything (sim + arm + fpga) and stage dist/ for MiSTer
   ./scripts/build.sh release  # Package dist/ into a MiSTer SD-root release zip
   ```
   > **Note:** `./scripts/build.sh deploy` pushes directly from `dist/`. Both `arm` and `fpga` automatically refresh `dist/` after compiling; if you only edit shell scripts (`sw/scripts/*.sh` or `chd_lookup.py`), run `./scripts/build.sh package` (or `make package`) before deploying.
7. **Deploy to SuperStationᵒⁿᵉ over SSH**:
   ```bash
   ./scripts/build.sh deploy mister
   ```

## Usage on MiSTer / SuperStationᵒⁿᵉ

A single unified FPGA core (`chd_accel.rbf`) and single ARM binary (`mister-chd-accel`) support three convenient ways to run on your TV or over SSH:

### 1. MiSTer Scripts Menu (Two Dedicated Launchers)
- **`Scripts -> chd_converter`** (`/media/fat/Scripts/chd_converter.sh`) — Opens directly on the **CUE / BIN / ISO Batch Converter** HDMI page (with one-click jumps to the CHD Extractor and SuperDock Ripper pages) and restores `menu.rbf` when you quit.
- **`Scripts -> chd_ripper`** (`/media/fat/Scripts/chd_ripper.sh`) — Opens directly on the **SuperDock Optical Disc Ripper** HDMI page (auto-scans `/dev/sr0`, resolves Redump title, lets you pick MiSTer Auto / Drive / Explicit destination, and restores `menu.rbf` when you quit).

### 2. Direct Core Launch (`_Utility -> chd_accel`) & Core OSD Sub-Menus
Loading **`_Utility -> chd_accel`** directly from the MiSTer Core Menu launches the **Neutral Home** HDMI screen (with bidirectional live sync between the HDMI UI and MiSTer Core OSD — toggling options in either place updates the other, and **Save Settings** in the Core OSD persists them across reboots). Pressing the MiSTer OSD button (`F12` / controller Menu) opens three sub-menus plus shared top-level controls:
- **`Rip Optical Disc` (P1)** — Rip Drive (`MiSTer Auto` / `USB0` / `SD (fat)`), Eject After Rip, Redump Lookup, and **`Start Disc Rip`** trigger.
- **`Convert CUE / ISO` (P2)** — Convert Source (`MiSTer Auto` / `USB0` / `SD (fat)`), Recursive Scan, Delete Originals, and **`Start Batch Convert`** trigger.
- **`Extract CHD -> CUE/ISO` (P3)** — Extract Source (`MiSTer Auto` / `USB0` / `SD (fat)`), Extract Format (`BIN+CUE` / `Split BIN` / `ISO auto`), Delete Source CHD (`Off` / `On Verified`), and **`Start CHD Extract`** trigger.
- **Top-Level Shared Options** — **Engine (`FPGA Accel` / `ARM Software`)**, **Compression (`High (FPGA L6)` / `Fast (FPGA L3)` / `Ultra SDRAM (Reload)` / `Hybrid (FPGA+ARM)` / `Archival (L12)` / `Max (L19)`)**, **Zstd Level (`1..19`, auto-synced with Compression Mode)**, Audio Codec (`FLAC` / `Zstd`), Hunk Size (`8 frames` / `4 frames`), **`Cancel Running Job`**, and `Reset Accelerator` (all live-synced bidirectionally with the HDMI screens; switching to/from `Ultra SDRAM (Reload)` automatically reloads the matching `.rbf` bitstream with hardware BIST fallback if no SDRAM is present).

#### Background Core Watcher (`chd_watcher.sh`) — How It Works & How to Disable It
> **Note:** To make direct `_Utility -> chd_accel` launches interactive without going through the Scripts menu, `./scripts/build.sh deploy` installs a lightweight background watcher (`/media/fat/Scripts/.chd_accel/chd_watcher.sh`) in **`/media/fat/linux/user-startup.sh`**.
>
> - **Zero overhead when idle:** Checks `/tmp/CORENAME` once per second using shell built-ins (~0% CPU) and only launches the HDMI UI while `CHDAccel` is the active core.
> - **Automatic yield:** Immediately yields control whenever you switch to another MiSTer core or run `chd_converter.sh` / `chd_ripper.sh` / CLI commands.
> - **How to disable or uninstall at any time:**
>   1. **Clean uninstall (recommended):** Run `/media/fat/Scripts/.chd_accel/chd_watcher.sh --uninstall` over SSH — removes the marked block from `/media/fat/linux/user-startup.sh` and stops the watcher.
>   2. **Manual removal:** Delete the `# BEGIN mister-chd-accel watcher` … `# END mister-chd-accel watcher` lines from `/media/fat/linux/user-startup.sh`.
>   3. **Temporary pause (without editing `user-startup.sh`):** Run `touch /media/fat/Scripts/.chd_accel/disable_watcher` (remove the file to re-enable).
>   4. **Skip during deploy:** Pass `--no-watcher` to `./scripts/build.sh deploy --no-watcher <host>`.
>   5. **Check status:** Run `/media/fat/Scripts/.chd_accel/chd_watcher.sh --status`.
>
> Even with the watcher disabled, both `Scripts -> chd_converter`, `Scripts -> chd_ripper`, and all SSH CLI commands continue to work normally.

### 3. SSH / CLI Commands

```bash
# Interactive HDMI / gamepad TUI pages
/media/fat/Scripts/chd_converter.sh               # Opens CUE / ISO Batch Converter page
/media/fat/Scripts/chd_ripper.sh                  # Opens SuperDock Optical Ripper page
/media/fat/Scripts/chd_converter.sh --ui-extract  # Opens CHD Extractor (.chd -> .cue/.bin/.iso) page
/media/fat/Scripts/chd_converter.sh --ui-home     # Opens Neutral Home page

# Batch convert .cue/.bin and .iso files recursively (Compression modes: --high [default], --fast, --ultra/--sdram-chains, --hybrid --level 1..19, --archival, --max)
/media/fat/Scripts/chd_converter.sh --cli /media/usb0/games/PSX
/media/fat/Scripts/chd_converter.sh --cli /media/usb0/games/PSX --fast
/media/fat/Scripts/chd_converter.sh --cli /media/usb0/games/PSX --ultra               # Auto-loads chd_accel_sdram.rbf (64K x 16-deep chains; BIST fallback to --high)
/media/fat/Scripts/chd_converter.sh --cli /media/usb0/games/PSX --archival            # Hybrid FPGA SHA-1/FLAC + dual-core ARM libzstd L12
/media/fat/Scripts/chd_converter.sh --cli /media/usb0/games/PSX --level 9             # Auto-selects Hybrid mode at libzstd level 9

# Batch convert and delete originals after verified CHD creation, plus verify & clean up originals for already-existing CHDs
/media/fat/Scripts/chd_converter.sh --cli /media/usb0/games/PSX --delete --delete-existing

# Extract .chd archive(s) directly alongside each .chd file with FPGA HW SHA-1/CRC-16 verify
/media/fat/Scripts/chd_converter.sh --extract /media/usb0/games/PSX/Game.chd                        # Single .bin + .cue (default)
/media/fat/Scripts/chd_converter.sh --extract /media/usb0/games/PSX --extract-format split          # Redump per-track .bin + .cue
/media/fat/Scripts/chd_converter.sh --extract /media/usb0/games/PSX --extract-format iso            # 2048B .iso (auto-fallback on audio)

# Non-destructive multi-mode CHD benchmark suite (extracts if needed, runs modes, prints Markdown table, restores original .chd & cleans up)
/media/fat/Scripts/chd_converter.sh --test "/media/usb0/games/PSX/Armored Core (USA)"                                   # Default: fast,high,ultra,sw
/media/fat/Scripts/chd_converter.sh --test "/media/usb0/games/PSX/Armored Core (USA)" --test-modes high,ultra,archival  # Custom mode list (fast,high,ultra,hybrid,archival,max,sw,l1..l19)
/media/fat/Scripts/chd_converter.sh --extract /media/usb0/games/PSX/Game.chd --sw --delete-chd      # Software fallback + delete verified .chd

# Identify an inserted SuperDock optical disc (console, serial, Redump title, destination folder)
/media/fat/Scripts/chd_ripper.sh --rip-info

# Rip a physical disc using MiSTer drive priority (usb0..5 -> network -> fat/cifs -> fat) & eject
/media/fat/Scripts/chd_ripper.sh --eject

# Rip to a specific drive (still auto-detects console folder, e.g. /media/fat/games/PSX/...)
/media/fat/Scripts/chd_ripper.sh --drive fat

# Rip to an explicit destination folder (skips auto <System> folder)
/media/fat/Scripts/chd_ripper.sh --dest /media/usb0/my_rips
```

> **Filename Sanitization (Expected Renaming Behavior):** To ensure extracted `.cue`/`.bin`/`.iso` files (as well as ripped `.chd` names) are valid on MiSTer FAT32/exFAT SD cards and USB drives and never create hidden files or malformed `.cue` entries, characters that are illegal on FAT/exFAT or unsafe in paths/CUE sheets (`:`, `*`, `?`, `<`, `>`, `|`, `"`, `/`, `\`, and ASCII control characters) are automatically replaced with `_`, and leading/trailing dots (`.`) are stripped. For example, `.Game: Part 1?.chd` extracts alongside it as `Game_ Part 1_.cue` + `Game_ Part 1_.bin`.

## Documentation Index

- **[Performance & Compression Benchmarks](docs/PERFORMANCE.md)** — Real SuperStationᵒⁿᵉ hardware benchmarks comparing `v1.9 --high` (no SDRAM), `--ultra` (`SDRAM-64K`), Hybrid `--archival`/`--max`, and ARM `--sw` across data-heavy and Redbook CDDA audio-heavy discs.
- **[System & FPGA Architecture](docs/ARCHITECTURE.md)** — How the Scripts-menu TUI keeps HDMI alive while loading the `.rbf`, HPS-to-FPGA bridge & DDR3 DMA design, Cyclone V LE/BRAM budget, parallel Zstd RTL microarchitecture, and hardware SHA-1 offload.
- **[CHD v5 & Conversion Pipeline](docs/CHD_SPEC_AND_PIPELINE.md)** — Exact `chdman createcd` compatibility spec, `cdzs` hunk framing, CD sector/subcode layout, FLAC vs Zstd audio handling, and crash-safe source deletion.
- **[Linux Host Tools (Debian / Ubuntu / Mint)](docs/HOST_TOOLS_LINUX.md)** — Docker setup (including Debian, Ubuntu, and Linux Mint `UBUNTU_CODENAME` instructions), Intel installer retrieval, and optional native tools (`chdman`, GTKWave).
- **[Development Roadmap](docs/DEVELOPMENT_ROADMAP.md)** — Step-by-step engineering milestones and verification gates.

## License & Third-Party Notices

This project is licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) for the full text, and [THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt) for complete third-party license notices (also bundled into `dist/.chd_accel/` and printable via `--version`).

### Third-Party Components & Metadata Sources
- **MiSTer FPGA `sys/` Framework** (`fpga/sys/`) — Copyright © Alexey Melnikov, Till Harbaum, and MiSTer contributors (GPL-3.0 / GPL-2.0-or-later).
- **[Zstandard (`zstd`)](https://github.com/facebook/zstd)** (`sw/third_party/zstd`) — Dual-licensed under BSD-3-Clause and GPL-2.0.
- **[`libchdr`](https://github.com/rtissera/libchdr)** (`sw/third_party/libchdr`, including `dr_flac`, `lzma`, `miniz`) — BSD-3-Clause / MIT / Public Domain.
- **[`libFLAC`](https://github.com/xiph/flac)** (`sw/third_party/flac`) — Xiph.Org BSD-3-Clause license.
- **Optical Disc Metadata:** Optional online title lookups query the community-maintained [Libretro Redump DAT database](https://github.com/libretro/libretro-database) (for console CD-ROMs), [MusicBrainz](https://musicbrainz.org/) (for Redbook Audio CDs), and [GnuDB](https://gnudb.org/) (Audio CD fallback).
