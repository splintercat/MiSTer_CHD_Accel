#!/usr/bin/env bash
# =============================================================================
# chd_ripper.sh — MiSTer Scripts Menu & SSH Launcher (SuperDock Optical Ripper)
# Installed to: /media/fat/Scripts/chd_ripper.sh
#
# Shares the single unified chd_accel.rbf bitstream and mister-chd-accel binary
# with chd_converter.sh under /media/fat/Scripts/.chd_accel/.
#
# Usage:
#   chd_ripper.sh                       # Interactive Optical Ripper HDMI TUI
#   chd_ripper.sh --rip-info            # Identify inserted disc without ripping
#   chd_ripper.sh --eject               # CLI direct rip + eject (MiSTer drive priority)
#   chd_ripper.sh --drive fat --eject   # CLI direct rip to /media/fat/games/<System>/
#   chd_ripper.sh --dest /media/usb0/x  # CLI direct rip to an explicit folder
# =============================================================================
set -euo pipefail

CONVERTER_SCRIPT="/media/fat/Scripts/chd_converter.sh"
if [[ ! -x "${CONVERTER_SCRIPT}" ]]; then
    CONVERTER_SCRIPT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/chd_converter.sh"
fi

if [[ ! -x "${CONVERTER_SCRIPT}" ]]; then
    echo "ERROR: Missing companion launcher: ${CONVERTER_SCRIPT}"
    exit 1
fi

# Interactive Scripts menu launch (no arguments): open directly on Ripper HDMI page!
if [[ $# -eq 0 ]]; then
    exec "${CONVERTER_SCRIPT}" --ui-rip
fi

# If caller already passed an explicit mode flag, forward as-is; otherwise default to --rip
has_mode=0
for arg in "$@"; do
    case "${arg}" in
        --rip|--rip-info|--cli|--probe|--ui-home|--ui-convert|--ui-rip|-h|--help)
            has_mode=1
            break
            ;;
    esac
done

if [[ "${has_mode}" -eq 1 ]]; then
    exec "${CONVERTER_SCRIPT}" "$@"
else
    exec "${CONVERTER_SCRIPT}" --rip "$@"
fi
