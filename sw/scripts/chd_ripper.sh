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

usage_ripper() {
    cat <<EOF
Usage: $(basename "$0") [options]

MiSTer SuperDock Optical Disc Ripper (CD-ROM / Audio CD -> CHD v5)

Modes:
  (no arguments)         Launch interactive SuperDock Ripper HDMI/Console TUI
  --rip                  Rip inserted disc directly to .chd (default when options are passed)
  --rip-info             Identify inserted disc (system, title, tracks, output path) without ripping

Rip Destination & Lookup:
  --device <dev>         Optical drive device (default: /dev/sr0)
  --drive <drv>          Rip to a specific drive root + auto <System> folder
                         (e.g. usb0..usb5, fat/sd, cifs, network, or /media/usb0)
  --dest <dir>           Rip to an explicit folder (skips auto <System> subfolder)
                         (default: MiSTer priority usb0..5 -> network -> fat/cifs -> fat)
  --name <title>         Override disc title (skips Redump / MusicBrainz lookup)
  --offline              Skip online Redump / MusicBrainz lookup (header / CD-Text / cache only)
  --eject                Eject optical disc tray after verified rip completes

Encoding & Safety:
  --high                 High: FPGA Custom FSE + Lazy2 + Huffman / SW L6 (default)
  --fast                 Fast: FPGA Fast / ARM SW Zstd L3
  --ultra, --sdram-chains Ultra: FPGA 64K x 16-deep SDRAM chains (loads SDRAM core)
  --hybrid               Hybrid: FPGA SHA-1/CRC16/FLAC LPC-12 + Dual-Core ARM Zstd
  --archival             Archival preset: Hybrid mode at ARM Zstd level 12
  --max                  Max preset: Hybrid mode at ARM Zstd level 19
  --compression <mode>   high | fast | ultra | hybrid | archival | max (default: high)
  --level <1..19>        Zstd level 1..19 (auto-switches compression mode to Hybrid)
  --audio flac|zstd      Audio track codec: flac (cdfl, HW LPC-12 default) or zstd
  --hunk-frames 8|4      Frames per hunk: 8 (19.6 KiB, default) or 4 (9.8 KiB, fast-seek)
  --overwrite            Overwrite existing .chd file (default: skip if already exists)
  --no-verify            Skip libchdr read-back verification after ripping
  --sw                   Force ARM software engine (skip Cyclone V FPGA offload)

Core Lifecycle:
  --restore-menu         Restore MiSTer menu.rbf on exit (default in CLI rip mode)
  --keep-core            Keep chd_accel.rbf loaded after exit
  -V, --version          Show version, GPL-3.0 notice, and third-party attributions
  -h, --help             Show this help

For CUE / BIN / ISO batch conversion, see: chd_converter.sh --help
EOF
}

CONVERTER_SCRIPT="/media/fat/Scripts/chd_converter.sh"
if [[ ! -x "${CONVERTER_SCRIPT}" ]]; then
    CONVERTER_SCRIPT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/chd_converter.sh"
fi

for arg in "$@"; do
    if [[ "${arg}" == "-h" || "${arg}" == "--help" ]]; then
        usage_ripper
        exit 0
    elif [[ "${arg}" == "-V" || "${arg}" == "--version" || "${arg}" == "--license" ]]; then
        exec "${CONVERTER_SCRIPT}" --version
    fi
done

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
        --rip|--rip-info|--cli|--extract|--probe|--ui-home|--ui-convert|--ui-rip|--ui-extract|-h|--help)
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
