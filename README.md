# MiSTer FPGA Hardware-Accelerated CHD (`cdzs`) Converter

A utility for the **MiSTer FPGA** ecosystem — specifically targeting the **Retro Remake SuperStationᵒⁿᵉ** (Cyclone V SE `5CSEBA6U23I7` with built-in **128 MB FPGA BGA SDRAM** and 1 GB HPS DDR3, while remaining compatible with DE10-Nano + 128 MB SDRAM setups) — that converts CD-ROM `.bin`/`.cue` images (single folder or recursive directory trees) into **CHD v5** files equivalent to `chdman createcd`, using **Zstandard (`cdzs`)** compression by default and offloading compression + SHA-1 hashing to parallel engines in the FPGA.

## Design Summary

| Aspect | Choice |
| :--- | :--- |
| **Target Hardware** | **SuperStationᵒⁿᵉ** (Cyclone V SE `5CSEBA6U23I7`, built-in **128 MB FPGA SDRAM**, 1 GB HPS DDR3, HDMI + ADV7125 analog video, built-in Wi-Fi/Ethernet); compatible with DE10-Nano + 128 MB SDRAM |
| **Launch & UI** | MiSTer **Scripts menu** (`/media/fat/Scripts/chd_converter.sh`) with controller/keyboard TUI over HDMI/analog video, loading a custom `.rbf` bitstream containing the MiSTer Linux framebuffer passthrough (`sys/`) + accelerator fabric |
| **FPGA Acceleration** | Parallel **fast-Zstd (levels 1–3 equivalent)** compression lanes + streaming **SHA-1** hardware engine |
| **CHD Codec Pipeline** | `cdzs` (CD Zstd) for data tracks; configurable **FLAC (`cdfl`)** on ARM or **Zstd (`cdzs`)** on FPGA for Redbook CD audio tracks |
| **Safe Deletion** | Optional deletion of `.cue` + referenced `.bin` files **only after** atomic write + full read-back CHD verification passes |
| **HDL & Simulation** | SystemVerilog / Verilog with **Verilator** + **Icarus Verilog** golden-vector testbenches against reference `zstd` / `chdman` |
| **Build Environment** | Self-contained **Docker** image (Intel Quartus Prime Lite **17.0.2**, Cyclone V support, ARMv7 `gnueabihf` cross-compiler, Verilator, Icarus Verilog) built and invoked from **Linux Mint 22.3** |

## Repository Layout

```text
mister-chd-accel/
├── README.md                        # This file
├── Makefile                         # Unified targets invoked inside the Docker container
├── docker/
│   ├── Dockerfile                   # Self-contained Quartus 17.0.2 + ARM GCC + Verilator image
│   └── installers/
│       └── README.md                # Required Intel Quartus 17.0.2 installer files & instructions
├── docs/
│   ├── ARCHITECTURE.md              # Cyclone V hardware/software co-design, DMA, Zstd RTL & resource budget
│   ├── CHD_SPEC_AND_PIPELINE.md     # Exact CHD v5 / cdzs / cdfl / SHA-1 format & safe deletion rules
│   ├── HOST_TOOLS_MINT.md           # Linux Mint 22.3 setup (Docker, Quartus downloads, host debug tools)
│   └── DEVELOPMENT_ROADMAP.md       # Phased milestones from passthrough .rbf to parallel Zstd hardware
├── scripts/
│   └── build.sh                     # Linux Mint wrapper script for Docker build, FPGA compile, sim, ARM, deploy
├── fpga/                            # Quartus project (.qpf/.qsf), MiSTer sys/ wrapper, SystemVerilog RTL
├── sim/                             # Verilator / Icarus Verilog testbenches and golden vectors
└── sw/                              # ARM Linux C/C++ host engine, TUI, CUE parser, CHD v5 muxer, MiSTer script
```

## Quick Start (Linux Mint 22.3)

1. **Install Docker on Linux Mint 22.3**: Follow [docs/HOST_TOOLS_MINT.md](docs/HOST_TOOLS_MINT.md) to set up Docker Engine.
2. **Download the 3 Intel Quartus Prime Lite 17.0.2 installers** into `docker/installers/`:
   - Sign in to your free Intel/Altera account at the [Quartus Prime Lite 17.0 for Linux Download Page](https://www.intel.com/content/www/us/en/software-kit/665980/quartus-prime-lite-edition-design-software-version-17-0-for-linux.html).
   - Once signed in, download these exact 3 files (~3.7 GB total) from the **Individual Files** and **Updates** tabs (or click the direct links below while signed in) and place them in `docker/installers/`:
     - **`QuartusLiteSetup-17.0.0.595-linux.run`** (~1.9 GB) — [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/QuartusLiteSetup-17.0.0.595-linux.run) (SHA-1: `99ccfb15962febceba64de2dc9b28c47e5a3b8df`)
     - **`cyclonev-17.0.0.595.qdz`** (~1.3 GB) — [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/cyclonev-17.0.0.595.qdz) (SHA-1: `2198dedb99866f38d43ff6c029d4bd668e2bbb59`)
     - **`QuartusSetup-17.0.2.602-linux.run`** (~460 MB) — [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std.2/602/update/QuartusSetup-17.0.2.602-linux.run) · [Alt link](https://download.altera.com/software/std/17.0/updates/2/unified/QuartusSetup-17.0.2.602-linux.run) (SHA-1: `cdc0389947ba6d3fb3206ac9840549c9fb38b093`)
   - Verify the downloaded files' SHA-1 checksums:
     ```bash
     ./scripts/build.sh verify-installers
     ```
3. **Build the Docker image**:
   ```bash
   ./scripts/build.sh image
   ```
4. **Verify the container toolchain**:
   ```bash
   ./scripts/build.sh check
   ```
5. **Run builds inside the container**:
   ```bash
   ./scripts/build.sh sim      # Run RTL simulations (Verilator / Icarus Verilog)
   ./scripts/build.sh arm      # Cross-compile the ARM Linux TUI & host engine
   ./scripts/build.sh fpga     # Compile the Cyclone V .rbf bitstream via Quartus 17.0.2
   ./scripts/build.sh all      # Build everything and stage dist/ for MiSTer
   ```
6. **Deploy to SuperStationᵒⁿᵉ over SSH** (optional):
   ```bash
   ./scripts/build.sh deploy 192.168.1.50
   ```

## Documentation Index

- **[System & FPGA Architecture](docs/ARCHITECTURE.md)** — How the Scripts-menu TUI keeps HDMI alive while loading the `.rbf`, HPS-to-FPGA bridge & DDR3 DMA design, Cyclone V LE/BRAM budget, parallel Zstd RTL microarchitecture, and hardware SHA-1 offload.
- **[CHD v5 & Conversion Pipeline](docs/CHD_SPEC_AND_PIPELINE.md)** — Exact `chdman createcd` compatibility spec, `cdzs` hunk framing, CD sector/subcode layout, FLAC vs Zstd audio handling, and crash-safe source deletion.
- **[Linux Mint 22.3 Host Tools](docs/HOST_TOOLS_MINT.md)** — Docker setup (handling Mint 22.3's Ubuntu `noble` base), Intel installer retrieval, and optional native tools (`chdman`, GTKWave).
- **[Development Roadmap](docs/DEVELOPMENT_ROADMAP.md)** — Step-by-step engineering milestones and verification gates.
