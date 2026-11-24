# Host Tools & Environment Setup (Debian / Ubuntu / Linux Mint)

This guide covers everything you need on **Debian**, **Ubuntu**, **Linux Mint**, or any modern x86_64 Linux host with Docker Engine to clone the repository (with submodules), build the self-contained Docker toolchain, simulate RTL, compile Cyclone V `.rbf` bitstreams, and cross-compile the ARM Linux MiSTer binary.

---

## 0. Clone Repository & Third-Party Submodules

The ARM software and Verilator testbenches depend on three Git submodules under `sw/third_party/` (`zstd`, `libchdr`, and `flac`). Clone with `--recurse-submodules`:

```bash
git clone --recurse-submodules <repo-url>
cd mister-chd-accel
```

If you already cloned without `--recurse-submodules`, pull them in before running any `sim`, `arm`, or `all` build:

```bash
git submodule update --init --recursive
```

---

## 1. Install Docker Engine

### Ubuntu (22.04 LTS / 24.04 LTS+)

```bash
# 1. Remove any conflicting distro docker packages
sudo apt-get remove -y docker.io docker-doc docker-compose docker-compose-v2 podman-docker containerd runc || true

# 2. Install prerequisites
sudo apt-get update
sudo apt-get install -y ca-certificates curl gnupg

# 3. Add Docker's official GPG key
sudo install -m 0755 -d /etc/apt/keyrings
curl -fsSL https://download.docker.com/linux/ubuntu/gpg | sudo gpg --dearmor -o /etc/apt/keyrings/docker.gpg
sudo chmod a+r /etc/apt/keyrings/docker.gpg

# 4. Add Docker's Ubuntu repository
. /etc/os-release
echo \
  "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.gpg] https://download.docker.com/linux/ubuntu \
  ${VERSION_CODENAME} stable" | \
  sudo tee /etc/apt/sources.list.d/docker.list > /dev/null

# 5. Install Docker Engine & Buildx
sudo apt-get update
sudo apt-get install -y docker-ce docker-ce-cli containerd.io docker-buildx-plugin docker-compose-plugin

# 6. Allow running docker without sudo (log out & back in after running this)
sudo usermod -aG docker "$USER"
```

### Debian (12 Bookworm / 13 Trixie)

```bash
# 1. Remove any conflicting distro docker packages
sudo apt-get remove -y docker.io docker-doc docker-compose podman-docker containerd runc || true

# 2. Install prerequisites
sudo apt-get update
sudo apt-get install -y ca-certificates curl gnupg

# 3. Add Docker's official GPG key
sudo install -m 0755 -d /etc/apt/keyrings
curl -fsSL https://download.docker.com/linux/debian/gpg | sudo gpg --dearmor -o /etc/apt/keyrings/docker.gpg
sudo chmod a+r /etc/apt/keyrings/docker.gpg

# 4. Add Docker's Debian repository
. /etc/os-release
echo \
  "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.gpg] https://download.docker.com/linux/debian \
  ${VERSION_CODENAME} stable" | \
  sudo tee /etc/apt/sources.list.d/docker.list > /dev/null

# 5. Install Docker Engine & Buildx
sudo apt-get update
sudo apt-get install -y docker-ce docker-ce-cli containerd.io docker-buildx-plugin docker-compose-plugin

# 6. Allow running docker without sudo (log out & back in after running this)
sudo usermod -aG docker "$USER"
```

### Linux Mint (21.x / 22.x)

> **Linux Mint Gotcha:** Docker's official Ubuntu instructions use `$VERSION_CODENAME` from `/etc/os-release`, which evaluates to Mint's codename (e.g. `xia` / `wilma` / `zena`) instead of Ubuntu's! On Linux Mint 21.x/22.x, follow the **Ubuntu** steps above, replacing `${VERSION_CODENAME}` in step 4 with **`${UBUNTU_CODENAME}`** (e.g. `noble` on Mint 22.x):
>
> ```bash
> . /etc/os-release
> echo \
>   "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.gpg] https://download.docker.com/linux/ubuntu \
>   ${UBUNTU_CODENAME} stable" | \
>   sudo tee /etc/apt/sources.list.d/docker.list > /dev/null
> ```
>
> *(If you are on **LMDE** — Linux Mint Debian Edition — follow the **Debian** section above using `${DEBIAN_CODENAME}` instead of `${VERSION_CODENAME}`.)*

### Verify Docker

After logging out and back in so your `docker` group membership takes effect:
```bash
docker --version
docker run --rm hello-world
```

---

## 2. Obtain Intel Quartus Prime Lite 17.0.2 Installers

The MiSTer FPGA project standardizes on **Intel Quartus Prime Lite 17.0.2** (`17.0.0.595` base + Cyclone V device support + `17.0.2.602` update) because MiSTer's `sys/` PLLs, HPS Qsys IP, and timing constraints are verified against 17.0.2.

### Step-by-Step Download Instructions (Intel/Altera Account Required)

1. Open the official **[Quartus Prime Lite Edition 17.0 for Linux Download Page](https://www.intel.com/content/www/us/en/software-kit/665980/quartus-prime-lite-edition-design-software-version-17-0-for-linux.html)** and sign in to your free Intel/Altera account.
2. Once signed in, download these **three exact files** (~3.7 GB total) — either from the page's **Individual Files** + **Updates** tabs, or using the direct links below in your signed-in browser — and place them in `docker/installers/`:

| Required File | Where on Portal / Direct Link (Once Signed In) | Approx. Size | Official SHA-1 |
| :--- | :--- | :---: | :--- |
| `QuartusLiteSetup-17.0.0.595-linux.run` | **Individual Files** → *Quartus Prime (includes Nios II EDS)* · [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/QuartusLiteSetup-17.0.0.595-linux.run) | ~1.9 GB | `99ccfb15962febceba64de2dc9b28c47e5a3b8df` |
| `cyclonev-17.0.0.595.qdz` | **Individual Files** → *Cyclone V device support* · [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/cyclonev-17.0.0.595.qdz) | ~1.3 GB | `2198dedb99866f38d43ff6c029d4bd668e2bbb59` |
| `QuartusSetup-17.0.2.602-linux.run` | **Updates** → *Quartus Prime Update 17.0.2* · [Direct link](https://download.altera.com/akdlm/software/acdsinst/17.0std.2/602/update/QuartusSetup-17.0.2.602-linux.run) · [Alt link](https://download.altera.com/software/std/17.0/updates/2/unified/QuartusSetup-17.0.2.602-linux.run) | ~460 MB | `cdc0389947ba6d3fb3206ac9840549c9fb38b093` |

3. Verify all three files are present and uncorrupted before building the Docker image:
   ```bash
   ./scripts/build.sh verify-installers
   ```

> **Disk Space Warning:** Building the Docker image temporarily requires **~25 GB of free disk space** (installer files + unpacked Quartus install + Docker layers). The final image settles around **~9–11 GB**.

---

## 3. Recommended Native Host Tools (Debian / Ubuntu / Linux Mint)

While all FPGA compilation, ARM cross-compilation, and RTL simulation run cleanly inside Docker, installing these lightweight native tools on your Linux host improves day-to-day productivity:

```bash
sudo apt-get update
sudo apt-get install -y \
    git \
    gtkwave \
    mame-tools \
    zstd \
    openssh-client \
    rsync
```

| Tool | Why It Helps on the Host |
| :--- | :--- |
| **`mame-tools` (`chdman`)** | Golden reference tool! Run `chdman verify -i out.chd` and `chdman info -i out.chd` on your host to validate every CHD generated by simulation or MiSTer. |
| **`gtkwave`** | Inspect `.vcd` / `.fst` simulation waveforms generated by Verilator / Icarus Verilog inside Docker. |
| **`zstd`** | Quickly verify raw RFC 8878 Zstd frames emitted by RTL testbenches (`zstd -t frame.zst`). |
| **`openssh-client` / `rsync`** | Used by `./scripts/build.sh deploy <mister-host>` to push updated `.rbf` and ARM binaries directly to your SuperStationᵒⁿᵉ / DE10-Nano. |

### Optional Editor Setup
- **VS Code** with the **TerosHDL** or **Verilog-HDL/SystemVerilog** + **C/C++** extensions provides fast linting and navigation while `./scripts/build.sh` handles all builds inside Docker.

---

## 4. What Lives Inside the Docker Container

The self-contained `docker/Dockerfile` installs everything needed so builds are 100% reproducible regardless of host distro or OS upgrades:

- **Base OS:** `ubuntu:18.04` (native compatibility with Quartus 17.0.2 legacy 32/64-bit shared libraries like `libpng12` and `libncurses5`)
- **FPGA Toolchain:** Intel Quartus Prime Lite `17.0.2.602` + Cyclone V device files (`quartus_sh`, `quartus_map`, `quartus_fit`, `quartus_asm`, `quartus_sta`, `quartus_cpf`)
- **ARM Cross-Compiler:** `gcc-arm-linux-gnueabihf`, `g++-arm-linux-gnueabihf`, `binutils-arm-linux-gnueabihf`, `pkg-config`, plus ARMv7 development libraries (`zlib`, `libzstd`, `libflac`, `libncurses` or static-built deps) targeting MiSTer's Linux runtime
- **RTL Simulation & Verification:** `verilator`, `iverilog` (Icarus Verilog), `python3`, `zstd`, `cmake`, `make`, `ninja-build`
