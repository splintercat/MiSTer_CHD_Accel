# syntax=docker/dockerfile:1.4
# =============================================================================
# Self-Contained MiSTer FPGA Build Environment
#   - Intel Quartus Prime Lite 17.0.2.602 (Cyclone V SE 5CSEBA6U23I7)
#   - ARMv7 hard-float cross-compiler (arm-linux-gnueabihf) for DE10-Nano HPS
#   - SystemVerilog / Verilog simulation (Verilator + Icarus Verilog)
#   - Host reference verification libraries (libzstd, libFLAC, zlib)
#
# Build using: ./scripts/build.sh image
#   (requires Docker BuildKit and the 3 Intel installers in docker/installers/)
# =============================================================================

FROM ubuntu:18.04

ARG DEBIAN_FRONTEND=noninteractive
ARG QUARTUS_DIR=/opt/intelFPGA_lite/17.0

# -----------------------------------------------------------------------------
# 1. System libraries (Quartus 17.0.2 deps), ARM cross-toolchain, & RTL sim tools
# -----------------------------------------------------------------------------
RUN apt-get update && apt-get install -y --no-install-recommends \
    # Base build utilities
    build-essential \
    ca-certificates \
    cmake \
    cpio \
    curl \
    file \
    git \
    locales \
    make \
    ninja-build \
    pkg-config \
    python3 \
    python3-pip \
    unzip \
    xz-utils \
    # Quartus 17.0.2 headless runtime dependencies
    fontconfig \
    libfontconfig1 \
    libfreetype6 \
    libglib2.0-0 \
    libncurses5 \
    libpng16-16 \
    libsm6 \
    libstdc++6 \
    libx11-6 \
    libxext6 \
    libxft2 \
    libxi6 \
    libxrender1 \
    zlib1g \
    # ARMv7 hard-float cross-compiler for MiSTer Linux (DE10-Nano HPS)
    # Note: Ubuntu 18.04 glibc 2.27 target stays compatible with MiSTer's Linux rootfs
    gcc-arm-linux-gnueabihf \
    g++-arm-linux-gnueabihf \
    binutils-arm-linux-gnueabihf \
    # RTL simulation & golden-vector verification tools
    iverilog \
    verilator \
    zstd \
    libzstd-dev \
    libflac-dev \
    zlib1g-dev \
    libncurses5-dev \
    && locale-gen en_US.UTF-8 \
    && rm -rf /var/lib/apt/lists/*

ENV LANG=en_US.UTF-8 \
    LC_ALL=en_US.UTF-8

# -----------------------------------------------------------------------------
# 2. Install Intel Quartus Prime Lite 17.0.0.595 + Cyclone V + 17.0.2.602 Patch
#    Uses BuildKit bind mount so the ~3.7 GB installers are NEVER baked into
#    any Docker image layer.
# -----------------------------------------------------------------------------
RUN --mount=type=bind,source=docker/installers,target=/installers,readonly \
    set -eux; \
    BASE_RUN="QuartusLiteSetup-17.0.0.595-linux.run"; \
    DEV_QDZ="cyclonev-17.0.0.595.qdz"; \
    UPD_RUN="QuartusSetup-17.0.2.602-linux.run"; \
    for f in "$BASE_RUN" "$DEV_QDZ" "$UPD_RUN"; do \
        if [ ! -f "/installers/$f" ]; then \
            echo "ERROR: Missing required installer file: docker/installers/$f" >&2; \
            echo "See docker/installers/README.md for download instructions." >&2; \
            exit 1; \
        fi; \
    done; \
    # Stage base installer + Cyclone V .qdz into ephemeral /tmp (chmod +x in case host
    # mount is ro/noexec), install, clean up, then apply 17.0.2 update inside the same
    # RUN layer so installers leave 0 bytes in the final image.
    mkdir -p /tmp/qinstall; \
    cp "/installers/$BASE_RUN" "/installers/$DEV_QDZ" /tmp/qinstall/; \
    chmod +x "/tmp/qinstall/$BASE_RUN"; \
    echo ">>> Installing Quartus Prime Lite 17.0.0.595 (Cyclone V)..." && \
    "/tmp/qinstall/$BASE_RUN" \
        --mode unattended \
        --unattendedmodeui none \
        --installdir "${QUARTUS_DIR}" \
        --disable-components quartus_help,modelsim_ase,modelsim_ae,arria_lite,cyclone,cyclone10lp,max,max10,quartus_update; \
    rm -f "/tmp/qinstall/$BASE_RUN" "/tmp/qinstall/$DEV_QDZ"; \
    cp "/installers/$UPD_RUN" /tmp/qinstall/; \
    chmod +x "/tmp/qinstall/$UPD_RUN"; \
    echo ">>> Applying Quartus Prime 17.0.2.602 Update..." && \
    "/tmp/qinstall/$UPD_RUN" \
        --mode unattended \
        --unattendedmodeui none \
        --installdir "${QUARTUS_DIR}"; \
    rm -rf /tmp/qinstall; \
    rm -rf "${QUARTUS_DIR}/uninstall" "${QUARTUS_DIR}/logs"

# -----------------------------------------------------------------------------
# 3. Environment configuration
# -----------------------------------------------------------------------------
ENV QUARTUS_ROOTDIR="${QUARTUS_DIR}/quartus" \
    QSYS_ROOTDIR="${QUARTUS_DIR}/quartus/sopc_builder/bin" \
    SOPC_KIT_NIOS2="${QUARTUS_DIR}/nios2eds" \
    PATH="${QUARTUS_DIR}/quartus/bin:${QUARTUS_DIR}/quartus/sopc_builder/bin:${PATH}" \
    CROSS_COMPILE="arm-linux-gnueabihf-"

# Keep HOME writable when container is invoked with --user $(id -u):$(id -g)
ENV HOME=/tmp/builder_home
RUN mkdir -p /workspace /tmp/builder_home && chmod 0777 /tmp/builder_home

WORKDIR /workspace

CMD ["/bin/bash"]
