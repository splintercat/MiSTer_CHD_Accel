#!/usr/bin/env bash
# =============================================================================
# chd_converter.sh — MiSTer Scripts Menu & SSH Launcher
# Installed to: /media/fat/Scripts/chd_converter.sh
# Assets in:    /media/fat/Scripts/.chd_accel/
#                 ├── mister-chd-accel   (Phase 1+ TUI & CLI converter)
#                 ├── chd_probe          (Phase 0 FPGA mailbox probe)
#                 └── chd_accel.rbf      (Cyclone V FPGA bitstream)
#
# Usage:
#   chd_converter.sh                       # Interactive TUI (HDMI / SSH)
#   chd_converter.sh --cli [opts] <path>   # Non-interactive CLI batch mode
#   chd_converter.sh --help                # Show converter CLI help
#   chd_converter.sh --probe [--restore-menu]  # Run Phase 0 FPGA hardware probe
# =============================================================================
set -euo pipefail

ASSET_DIR="/media/fat/Scripts/.chd_accel"
APP_BIN="${ASSET_DIR}/mister-chd-accel"
PROBE_BIN="${ASSET_DIR}/chd_probe"
RBF_PATH="${ASSET_DIR}/chd_accel.rbf"
MISTER_CMD="/dev/MiSTer_cmd"
MENU_RBF="/media/fat/menu.rbf"

export TERM="${TERM:-linux}"

send_mister_cmd() {
    local cmd_str="$1"
    if [[ ! -e "${MISTER_CMD}" ]]; then
        return 1
    fi
    # Guard FIFO write with a short timeout so we never hang if Main_MiSTer is paused
    timeout 2 bash -c 'printf "%s\n" "$1" > "$2"' _ "${cmd_str}" "${MISTER_CMD}" </dev/null >/dev/null 2>&1
}

wait_for_fpga() {
    local tries=40
    while (( tries > 0 )); do
        if "${PROBE_BIN}" --quiet; then
            return 0
        fi
        sleep 0.15
        tries=$((tries - 1))
    done
    return 1
}

run_probe() {
    local restore_menu=0
    if [[ "${1:-}" == "--restore-menu" ]]; then
        restore_menu=1
    fi

    if [[ ! -x "${PROBE_BIN}" ]]; then
        echo "ERROR: Missing probe binary: ${PROBE_BIN}"
        exit 1
    fi
    if [[ ! -f "${RBF_PATH}" ]]; then
        echo "ERROR: Missing FPGA bitstream: ${RBF_PATH}"
        exit 1
    fi

    cleanup_probe() {
        if [[ "${restore_menu}" -eq 1 && -f "${MENU_RBF}" ]]; then
            echo "Restoring MiSTer menu (${MENU_RBF})..."
            send_mister_cmd "load_core ${MENU_RBF}" || true
        fi
    }
    trap cleanup_probe EXIT

    echo "============================================================"
    echo "  MiSTer CHD Accelerator (SuperStation One) — FPGA Probe"
    echo "============================================================"

    if "${PROBE_BIN}" --quiet; then
        echo "[OK] chd_accel.rbf is already active in FPGA."
    else
        echo "[INFO] chd_accel.rbf not yet loaded; requesting Main_MiSTer load_core..."
        if ! send_mister_cmd "load_core ${RBF_PATH}"; then
            echo
            echo "[INFO] Main_MiSTer is paused while this Scripts menu session is open."
            echo "       To probe the FPGA from the TV:"
            echo "         1) Run via SSH: /media/fat/Scripts/chd_converter.sh --probe"
            echo "         2) Or load chd_accel.rbf first, then run from Scripts."
            echo
            sleep 5
            exit 0
        fi

        if ! wait_for_fpga; then
            echo "[ERROR] Timed out waiting for chd_accel.rbf DDR3 mailbox at 0x30000000."
            exit 1
        fi
        echo "[OK] chd_accel.rbf loaded and responding!"
    fi

    echo
    "${PROBE_BIN}"

    if [[ "$(tty 2>/dev/null || true)" == /dev/tty* ]]; then
        echo
        echo "Press any key (or wait 8 seconds) to return..."
        read -r -n 1 -t 8 || true
    fi
}

if [[ "${1:-}" == "--probe" ]]; then
    shift
    run_probe "$@"
    exit 0
fi

if [[ ! -x "${APP_BIN}" ]]; then
    echo "ERROR: Missing converter binary: ${APP_BIN}"
    echo "       Re-deploy with: ./scripts/build.sh deploy <mister-host>"
    exit 1
fi

restore_tty() {
    printf '\033[?25h\033[0m' 2>/dev/null || true
}
trap restore_tty EXIT

# Auto-load chd_accel.rbf for FPGA acceleration unless --sw or --help was passed
USE_FPGA=1
for arg in "$@"; do
    if [[ "${arg}" == "--sw" || "${arg}" == "-h" || "${arg}" == "--help" ]]; then
        USE_FPGA=0
        break
    fi
done

if [[ "${USE_FPGA}" -eq 1 && -x "${PROBE_BIN}" && -f "${RBF_PATH}" ]]; then
    if ! "${PROBE_BIN}" --quiet 2>/dev/null; then
        if send_mister_cmd "load_core ${RBF_PATH}"; then
            wait_for_fpga || true
        fi
    fi
fi

# Launch interactive TUI (no args) or pass CLI flags directly to mister-chd-accel
"${APP_BIN}" "$@"
