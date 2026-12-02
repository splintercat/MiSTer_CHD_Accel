#!/usr/bin/env bash
# =============================================================================
# chd_converter.sh — MiSTer Scripts Menu & SSH Launcher (CUE/ISO Batch Converter)
# Installed to: /media/fat/Scripts/chd_converter.sh
# Sibling:      /media/fat/Scripts/chd_ripper.sh (SuperDock Optical Ripper)
# Assets in:    /media/fat/Scripts/.chd_accel/
#                 ├── mister-chd-accel   (Unified HDMI/Console TUI & CLI engine)
#                 ├── chd_probe          (FPGA mailbox probe & self-test)
#                 ├── chd_lookup.py      (Redump title lookup & cache helper)
#                 ├── chd_watcher.sh     (Optional _Utility -> chd_accel watcher)
#                 └── chd_accel.rbf      (Cyclone V FPGA bitstream)
#
# Usage:
#   chd_converter.sh                       # Interactive Batch Converter HDMI TUI
#   chd_converter.sh --ui-home             # Interactive Neutral Home HDMI TUI
#   chd_converter.sh --ui-rip              # Interactive Optical Ripper HDMI TUI
#   chd_converter.sh --cli [opts] <path>   # Non-interactive CLI batch mode (auto-restores menu.rbf)
#   chd_converter.sh --rip [opts]          # Non-interactive SuperDock rip mode
#   chd_converter.sh --rip-info            # Identify inserted disc without ripping
#   chd_converter.sh --probe               # Run FPGA hardware probe & self-test
#   chd_converter.sh --help                # Show CLI help
# =============================================================================
set -euo pipefail

ASSET_DIR="/media/fat/Scripts/.chd_accel"
APP_BIN="${ASSET_DIR}/mister-chd-accel"
PROBE_BIN="${ASSET_DIR}/chd_probe"
RBF_PATH="${ASSET_DIR}/chd_accel.rbf"
SDRAM_RBF_PATH="${ASSET_DIR}/chd_accel_sdram.rbf"
MISTER_CMD="/dev/MiSTer_cmd"
MENU_RBF="/media/fat/menu.rbf"
BUSY_FLAG="/var/run/chd_accel.busy"
LOCK_FILE="/var/run/chd_accel.lock"
DAEMON_PID_FILE="/var/run/chd_daemon.pid"
LOCK_HELD=0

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

acquire_busy_lock() {
    # Atomic single-session FPGA mailbox lock (prevents TV TUI + SSH CLI collisions!)
    exec 8>>"${LOCK_FILE}"
    if ! flock -n 8 2>/dev/null; then
        local holder=""
        holder="$(cat "${BUSY_FLAG}" 2>/dev/null || true)"
        echo "ERROR: Another MiSTer CHD session is already using the FPGA mailbox${holder:+ (PID ${holder})}." >&2
        echo "       Close the active TV/Scripts UI (or wait for the other CLI job to finish)," >&2
        echo "       or pass --sw to run in ARM software mode without touching the FPGA." >&2
        exit 1
    fi
    LOCK_HELD=1
    printf '%s\n' "$$" > "${BUSY_FLAG}" 2>/dev/null || true

    # If the optional _Utility core-watcher daemon is running, wait briefly for it to yield
    if [[ -f "${DAEMON_PID_FILE}" ]]; then
        local dpid
        dpid="$(cat "${DAEMON_PID_FILE}" 2>/dev/null || true)"
        if [[ -n "${dpid}" ]] && kill -0 "${dpid}" 2>/dev/null; then
            local tries=15
            while (( tries > 0 )) && kill -0 "${dpid}" 2>/dev/null; do
                if (( tries == 8 )); then
                    kill -TERM "${dpid}" 2>/dev/null || true
                fi
                sleep 0.1
                tries=$((tries - 1))
            done
        fi
    fi

    # Final safety check: if any non-daemon mister-chd-accel is still running (e.g. started
    # before this lock existed), refuse to collide on the 0x30000000 DDR3 mailbox.
    local other_pid=""
    other_pid="$(ps w | awk '/mister-chd-accel/ && !/--core-daemon/ && !/awk/ {print $1; exit}')"
    if [[ -n "${other_pid}" ]]; then
        echo "ERROR: Another mister-chd-accel instance (PID ${other_pid}) is already running!" >&2
        echo "       Close it on the TV first (or run 'kill ${other_pid}'), then retry." >&2
        rm -f "${BUSY_FLAG}" 2>/dev/null || true
        LOCK_HELD=0
        exit 1
    fi
}

release_busy_lock() {
    if [[ "${LOCK_HELD}" -eq 1 ]]; then
        rm -f "${BUSY_FLAG}" 2>/dev/null || true
        LOCK_HELD=0
    fi
}

run_probe() {
    PROBE_RESTORE_MENU=0
    if [[ "${1:-}" == "--restore-menu" ]]; then
        PROBE_RESTORE_MENU=1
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
        local had_lock="${LOCK_HELD}"
        release_busy_lock
        if [[ "${had_lock}" -eq 1 && "${PROBE_RESTORE_MENU:-0}" -eq 1 && -f "${MENU_RBF}" ]]; then
            echo "Restoring MiSTer menu (${MENU_RBF})..."
            send_mister_cmd "load_core ${MENU_RBF}" || true
        fi
    }
    trap cleanup_probe EXIT
    acquire_busy_lock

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

print_version() {
    cat <<'EOF'
mister-chd-accel v1.9 (MiSTer FPGA Hardware-Accelerated CHD Utility)
License: GNU General Public License v3.0 (GPL-3.0)
This program comes with ABSOLUTELY NO WARRANTY; for details see LICENSE.
This is free software, and you are welcome to redistribute it under
certain conditions (see LICENSE and THIRD_PARTY_LICENSES.txt).

Third-Party Components:
  - MiSTer FPGA sys/ framework (Alexey Melnikov, Till Harbaum — GPL-3.0/GPL-2.0+)
  - Zstandard / libzstd (Meta Platforms, Inc. — BSD-3-Clause / GPL-2.0)
  - libchdr (Romain Tisserand — BSD-3-Clause; miniz/dr_flac/LZMA — Public Domain/MIT)
  - libFLAC (Josh Coalson, Xiph.Org Foundation — BSD-3-Clause)
  - Metadata lookups: Libretro Redump DATs, MusicBrainz, GnuDB
EOF
    if [[ -f "${ASSET_DIR}/LICENSE" ]]; then
        echo
        echo "Full license files: ${ASSET_DIR}/LICENSE and ${ASSET_DIR}/THIRD_PARTY_LICENSES.txt"
    fi
}

usage_converter() {
    cat <<EOF
Usage: $(basename "$0") [options] [target_folder_or_file]

MiSTer FPGA Hardware-Accelerated CUE / BIN / ISO -> CHD v5 Converter

Modes:
  (no arguments)         Launch interactive Batch Converter HDMI/Console TUI
  --ui-home              Launch TUI on Neutral Home page (Ripper + Converter + Extractor)
  --ui-extract           Launch TUI directly on CHD Extractor (.chd -> .cue/.bin/.iso) page
  --cli <path>           Non-interactive CLI conversion of a folder, .cue, or .iso -> .chd
  --extract <path>       Non-interactive CLI extraction of a folder or .chd -> .cue/.bin/.iso
  --probe                Load chd_accel.rbf (if needed) and run FPGA hardware self-test

Conversion Options:
  -r, --recursive        Recursively scan subdirectories (default)
  --no-recursive         Scan only the specified target directory
  --high                 High: FPGA Custom FSE + Lazy2 + Huffman / SW L6 (default)
  --fast                 Fast: FPGA Fast / ARM SW Zstd L3
  --ultra, --sdram-chains Ultra: FPGA 64K x 16-deep SDRAM chains (loads chd_accel_sdram.rbf)
  --hybrid               Hybrid: FPGA SHA-1/CRC16/FLAC LPC-12 + Dual-Core ARM Zstd
  --archival             Archival preset: Hybrid mode at ARM Zstd level 12
  --max                  Max preset: Hybrid mode at ARM Zstd level 19
  --compression <mode>   high | fast | ultra | hybrid | archival | max (default: high)
  --level <1..19>        Zstd level 1..19 (auto-switches compression mode to Hybrid)
  --audio flac|zstd      Audio track codec: flac (cdfl, HW LPC-12 default) or zstd
  --hunk-frames 8|4      Frames per hunk: 8 (19.6 KiB, default) or 4 (9.8 KiB, fast-seek)
  --delete               Delete original .bin/.cue/.iso ONLY after full libchdr verify passes
  --delete-existing      If .chd already exists, verify it and delete original .bin/.cue/.iso
  --overwrite            Overwrite existing output files (default: skip existing)
  --no-verify            Skip libchdr read-back verification (ignored if --delete is set)
  --sw                   Force ARM software engine (skip Cyclone V FPGA offload)

Extraction Options (--extract):
  --extract-format <fmt> bin (single .bin+.cue, default), split (Redump per-track), or iso
  --delete-chd           Delete source .chd ONLY after full rawsha1 verification passes

Core Lifecycle:
  --restore-menu         Restore MiSTer menu.rbf on exit (default in --cli mode)
  --keep-core            Keep chd_accel.rbf loaded after exit
  -V, --version          Show version, GPL-3.0 notice, and third-party attributions
  -h, --help             Show this help

For SuperDock optical disc ripping, see: chd_ripper.sh --help
EOF
}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    usage_converter
    exit 0
fi

if [[ "${1:-}" == "-V" || "${1:-}" == "--version" || "${1:-}" == "--license" ]]; then
    print_version
    exit 0
fi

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

# Parse launcher-specific flags (--restore-menu / --keep-core) and inspect mode
USE_FPGA=1
WANT_SDRAM_RBF=0
EXPECT_COMP_VAL=0
IS_CLI=0
HAS_UI_PAGE=0
FORCE_RESTORE_MENU=0
KEEP_CORE=0
AUTO_LOADED_FPGA=0
PASS_ARGS=()

for arg in "$@"; do
    if [[ "${EXPECT_COMP_VAL}" -eq 1 ]]; then
        EXPECT_COMP_VAL=0
        case "${arg}" in
            ultra|sdram|sdram-chains) WANT_SDRAM_RBF=1 ;;
            *)                        WANT_SDRAM_RBF=0 ;;
        esac
        PASS_ARGS+=("${arg}")
        continue
    fi
    case "${arg}" in
        --restore-menu)
            FORCE_RESTORE_MENU=1
            ;;
        --keep-core)
            KEEP_CORE=1
            ;;
        -h|--help)
            usage_converter
            exit 0
            ;;
        -V|--version|--license)
            print_version
            exit 0
            ;;
        --sw|--rip-info)
            USE_FPGA=0
            PASS_ARGS+=("${arg}")
            ;;
        --ultra|--sdram-chains)
            WANT_SDRAM_RBF=1
            PASS_ARGS+=("${arg}")
            ;;
        --high|--fast|--hybrid|--archival|--max|--level)
            WANT_SDRAM_RBF=0
            PASS_ARGS+=("${arg}")
            ;;
        --compression)
            EXPECT_COMP_VAL=1
            PASS_ARGS+=("${arg}")
            ;;
        --cli|--rip|--extract)
            IS_CLI=1
            PASS_ARGS+=("${arg}")
            ;;
        --ui-home|--ui-convert|--ui-rip|--ui-extract)
            HAS_UI_PAGE=1
            PASS_ARGS+=("${arg}")
            ;;
        *)
            PASS_ARGS+=("${arg}")
            ;;
    esac
done

# Default interactive Scripts launch opens directly on the Batch Converter page
if [[ "${IS_CLI}" -eq 0 && "${USE_FPGA}" -eq 1 && "${HAS_UI_PAGE}" -eq 0 ]]; then
    PASS_ARGS=(--ui-convert "${PASS_ARGS[@]+"${PASS_ARGS[@]}"}")
fi

on_exit() {
    printf '\033[?25h\033[0m' 2>/dev/null || true
    # Only restore MiSTer menu if THIS instance actually acquired the FPGA lock
    # (never kick an active TV session out to menu.rbf if we exited due to lock conflict!).
    if [[ "${LOCK_HELD}" -eq 1 && "${KEEP_CORE}" -eq 0 && -f "${MENU_RBF}" ]]; then
        if [[ "${FORCE_RESTORE_MENU}" -eq 1 || "${AUTO_LOADED_FPGA}" -eq 1 || ( "${IS_CLI}" -eq 1 && "${USE_FPGA}" -eq 1 ) ]]; then
            echo "[INFO] Restoring MiSTer menu (${MENU_RBF})..."
            send_mister_cmd "load_core ${MENU_RBF}" || true
        fi
    fi
    release_busy_lock
}
trap on_exit EXIT

# Auto-load chd_accel.rbf (or chd_accel_sdram.rbf for --ultra / --sdram-chains)
if [[ "${USE_FPGA}" -eq 1 ]]; then
    acquire_busy_lock
    TARGET_RBF="${RBF_PATH}"
    PROBE_REQ_FLAG="--require-standard"
    if [[ "${WANT_SDRAM_RBF}" -eq 1 && -f "${SDRAM_RBF_PATH}" ]]; then
        TARGET_RBF="${SDRAM_RBF_PATH}"
        PROBE_REQ_FLAG="--require-sdram"
    fi
    if [[ -x "${PROBE_BIN}" && -f "${TARGET_RBF}" ]]; then
        if ! "${PROBE_BIN}" --quiet "${PROBE_REQ_FLAG}" 2>/dev/null; then
            if send_mister_cmd "load_core ${TARGET_RBF}"; then
                AUTO_LOADED_FPGA=1
                wait_for_fpga || true
            fi
        fi
    fi
fi

# Launch interactive TUI or pass CLI flags directly to mister-chd-accel
"${APP_BIN}" "${PASS_ARGS[@]+"${PASS_ARGS[@]}"}"
