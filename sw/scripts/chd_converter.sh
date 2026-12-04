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

ASSET_DIR="${CHD_ACCEL_ASSET_DIR:-/media/fat/Scripts/.chd_accel}"
APP_BIN="${ASSET_DIR}/mister-chd-accel"
PROBE_BIN="${ASSET_DIR}/chd_probe"
RBF_PATH="${ASSET_DIR}/chd_accel.rbf"
SDRAM_RBF_PATH="${ASSET_DIR}/chd_accel_sdram.rbf"
MISTER_CMD="/dev/MiSTer_cmd"
MENU_RBF="/media/fat/menu.rbf"
LOCK_DIR="${CHD_ACCEL_LOCK_DIR:-/var/run}"
BUSY_FLAG="${LOCK_DIR}/chd_accel.busy"
LOCK_FILE="${LOCK_DIR}/chd_accel.lock"
DAEMON_PID_FILE="${LOCK_DIR}/chd_daemon.pid"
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
    local req_flag="${1:-}"
    local tries=45
    sleep 0.35
    while (( tries > 0 )); do
        if [[ -n "${req_flag}" ]]; then
            if "${PROBE_BIN}" --quiet "${req_flag}" 2>/dev/null; then
                return 0
            fi
        elif "${PROBE_BIN}" --quiet 2>/dev/null; then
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
  --test <path>          Non-destructive benchmark suite: extract (if needed), test modes,
                         print Markdown summary table, restore original .chd & clean up
  --test-modes <csv>     Modes for --test (default: fast,high,ultra,sw; supports:
                         fast, high, ultra, hybrid, archival, max, sw, l1..l19)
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

restore_mister_menu() {
    if [[ ! -f "${MENU_RBF}" ]]; then
        return 0
    fi
    echo "[INFO] Restoring MiSTer menu (${MENU_RBF})..."
    if send_mister_cmd "load_core ${MENU_RBF}"; then
        # Wait briefly for Main_MiSTer to actually begin unloading CHDAccel so a back-to-back
        # CLI invocation cannot probe the dying core and then race menu.rbf's FPGA reload.
        local tries=20
        while (( tries > 0 )); do
            if [[ -f /tmp/CORENAME ]] && [[ "$(tr -d '\r\n' < /tmp/CORENAME 2>/dev/null || true)" != "CHDAccel" ]]; then
                break
            fi
            if [[ -x "${PROBE_BIN}" ]] && ! "${PROBE_BIN}" --quiet 2>/dev/null; then
                break
            fi
            sleep 0.1
            tries=$((tries - 1))
        done
    fi
}

# Helper: load either standard (chd_accel.rbf) or SDRAM (chd_accel_sdram.rbf) FPGA variant
ensure_fpga_variant() {
    local want_sdram="$1"
    local target_rbf="${RBF_PATH}"
    local req_flag="--require-standard"
    if [[ "${want_sdram}" -eq 1 && -f "${SDRAM_RBF_PATH}" ]]; then
        target_rbf="${SDRAM_RBF_PATH}"
        req_flag="--require-sdram"
    fi
    if [[ -x "${PROBE_BIN}" && -f "${target_rbf}" ]]; then
        local core_ok=1
        if [[ -f /tmp/CORENAME ]] && [[ "$(tr -d '\r\n' < /tmp/CORENAME 2>/dev/null || true)" != "CHDAccel" ]]; then
            core_ok=0
        fi
        if [[ "${core_ok}" -eq 0 ]] || ! "${PROBE_BIN}" --quiet "${req_flag}" 2>/dev/null; then
            if send_mister_cmd "load_core ${target_rbf}"; then
                AUTO_LOADED_FPGA=1
                wait_for_fpga "${req_flag}" || wait_for_fpga || true
            fi
        fi
    fi
}

# Helper: extract & aggregate metrics from Telemetry block(s) in a log file (POSIX awk for BusyBox)
# Prints tab-separated: raw_mib  out_mib  ratio  speed  conv_s  ver_s  wall_s  bottleneck
parse_telemetry_log() {
    local logfile="$1"
    awk '
        BEGIN {
            n_discs = 0; got_size = 0; is_ext = 0; has_ver = 0;
            sum_raw = 0.0; sum_out = 0.0;
            sum_conv = 0.0; sum_ver = 0.0; sum_wall = 0.0;
            cur_conv = 0.0; max_conv = -1.0;
            cur_rat = ""; cur_spd = ""; best_bn = "";
        }
        /^  Telemetry:/ {
            if ($0 ~ /Batch Overall/) {
                n_discs = 0; got_size = 0; is_ext = 0; has_ver = 0;
                sum_raw = 0.0; sum_out = 0.0;
                sum_conv = 0.0; sum_ver = 0.0; sum_wall = 0.0;
                max_conv = -1.0; cur_rat = ""; cur_spd = ""; best_bn = "";
            }
            n_discs++;
            cur_conv = 0.0;
        }
        /^  Size[[:space:]]*:/ {
            if (index($0, "(.chd)") > 0) is_ext = 1;
            n = split($0, parts, "->");
            if (n >= 2) {
                if (match(parts[1], /[0-9]+\.[0-9]+/)) {
                    sum_raw += substr(parts[1], RSTART, RLENGTH) + 0.0;
                }
                if (match(parts[2], /[0-9]+\.[0-9]+/)) {
                    sum_out += substr(parts[2], RSTART, RLENGTH) + 0.0;
                    got_size = 1;
                }
                if (match(parts[2], /[0-9]+\.[0-9]+%/)) {
                    cur_rat = substr(parts[2], RSTART, RLENGTH);
                }
            }
        }
        /^  Throughput[[:space:]]*:/ {
            if (match($0, /[0-9]+\.[0-9]+ MiB\/s/)) {
                cur_spd = substr($0, RSTART, RLENGTH);
            }
            if (match($0, /(conv|extract)[[:space:]]+[0-9]+\.[0-9]+s/)) {
                s = substr($0, RSTART, RLENGTH);
                sub(/^(conv|extract)[[:space:]]+/, "", s);
                sub(/s$/, "", s);
                cur_conv = s + 0.0;
                sum_conv += cur_conv;
            }
            if (match($0, /ver[[:space:]]+[0-9]+\.[0-9]+s/)) {
                s = substr($0, RSTART, RLENGTH);
                sub(/^ver[[:space:]]+/, "", s);
                sub(/s$/, "", s);
                has_ver = 1;
                sum_ver += s + 0.0;
            }
            if (match($0, /wall[[:space:]]+[0-9]+\.[0-9]+s/)) {
                s = substr($0, RSTART, RLENGTH);
                sub(/^wall[[:space:]]+/, "", s);
                sub(/s$/, "", s);
                sum_wall += s + 0.0;
            }
        }
        /^  Bottleneck[[:space:]]*:/ {
            bn = $0;
            sub(/^  Bottleneck[[:space:]]*:[[:space:]]*/, "", bn);
            sub(/[[:space:]]+of (conversion|extraction) time\)/, ")", bn);
            if (cur_conv >= max_conv) {
                max_conv = cur_conv;
                best_bn = bn;
            }
        }
        END {
            if (!got_size) {
                print "ERR\tERR\tERR\tERR\tERR\tERR\tERR\tFAILED";
            } else {
                out_raw = sprintf("%.2f", sum_raw);
                out_out = sprintf("%.2f", sum_out);
                if (n_discs <= 1 && cur_rat != "") out_rat = cur_rat;
                else if (sum_raw > 0) out_rat = sprintf("%.1f%%", 100.0 * sum_out / sum_raw);
                else out_rat = "—";
                if (n_discs <= 1 && cur_spd != "") out_spd = cur_spd;
                else if (sum_conv > 0) out_spd = sprintf("%.2f MiB/s", (is_ext ? sum_out : sum_raw) / sum_conv);
                else out_spd = "—";
                out_conv = sprintf("%.1fs", sum_conv);
                out_ver = has_ver ? sprintf("%.1fs", sum_ver) : "—";
                out_wall = sprintf("%.1fs", sum_wall);
                printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", out_raw, out_out, out_rat, out_spd, out_conv, out_ver, out_wall, best_bn;
            }
        }
    ' "${logfile}"
}

# Non-destructive multi-mode CHD benchmark wrapper (--chd-test)
run_chd_test() {
    local target_path="$1"
    local modes_csv="$2"
    local recursive="$3"
    local user_delete="$4"
    shift 4
    local extra_flags=("$@")

    if [[ -z "${target_path}" ]]; then
        echo "ERROR: --test requires a target folder or file path." >&2
        exit 1
    fi
    if [[ -L "${target_path}" ]]; then
        echo "ERROR: Refusing symlink target '${target_path}'." >&2
        exit 1
    fi
    if [[ ! -e "${target_path}" ]]; then
        echo "ERROR: Target not found: ${target_path}" >&2
        exit 1
    fi

    # Validate --test-modes tokens before touching anything on disk
    local raw_modes=()
    local modes=()
    IFS=',' read -r -a raw_modes <<< "${modes_csv}"
    for m in "${raw_modes[@]}"; do
        m="${m,,}"
        m="${m//[[:space:]]/}"
        [[ -z "${m}" ]] && continue
        case "${m}" in
            fast|high|ultra|sdram|hybrid|archival|max|sw)
                [[ "${m}" == "sdram" ]] && m="ultra"
                modes+=("${m}")
                ;;
            l[1-9]|l1[0-9])
                modes+=("${m}")
                ;;
            *)
                echo "ERROR: Invalid mode '${m}' in --test-modes (valid: fast, high, ultra, hybrid, archival, max, sw, l1..l19)." >&2
                exit 1
                ;;
        esac
    done
    if [[ "${#modes[@]}" -eq 0 ]]; then
        echo "ERROR: --test-modes must contain at least one valid mode." >&2
        exit 1
    fi

    # Script-level state for EXIT/INT/TERM trap (locals go out of scope when run_chd_test returns!)
    CHD_TEST_SCAN_ROOT="${target_path}"
    local is_single_file=0
    if [[ -f "${target_path}" ]]; then
        is_single_file=1
        CHD_TEST_SCAN_ROOT="$(dirname "${target_path}")"
    fi

    CHD_TEST_DEPTH_ARGS=()
    if [[ "${recursive}" -eq 0 || "${is_single_file}" -eq 1 ]]; then
        CHD_TEST_DEPTH_ARGS=(-maxdepth 1)
    fi

    # Snapshot pre-existing .chd and .cue/.bin/.iso files
    declare -gA CHD_TEST_PRE_CHD_SET=()
    declare -gA CHD_TEST_PRE_SRC_SET=()
    local pre_chds=()
    local pre_src_targets=()
    local orig_chd_bytes=0

    if [[ "${is_single_file}" -eq 1 ]]; then
        local lc="${target_path,,}"
        if [[ "${lc}" == *.chd ]]; then
            pre_chds+=("${target_path}")
            CHD_TEST_PRE_CHD_SET["${target_path}"]=1
            orig_chd_bytes=$(( orig_chd_bytes + $(stat -c %s "${target_path}") ))
        elif [[ "${lc}" == *.cue || "${lc}" == *.iso ]]; then
            pre_src_targets+=("${target_path}")
        else
            echo "ERROR: Unsupported file for --test: ${target_path} (expected folder, .chd, .cue, or .iso)." >&2
            exit 1
        fi
    else
        while IFS= read -r -d '' f; do
            pre_chds+=("${f}")
            CHD_TEST_PRE_CHD_SET["${f}"]=1
            orig_chd_bytes=$(( orig_chd_bytes + $(stat -c %s "${f}") ))
        done < <(find "${CHD_TEST_SCAN_ROOT}" "${CHD_TEST_DEPTH_ARGS[@]+"${CHD_TEST_DEPTH_ARGS[@]}"}" -type f -iname '*.chd' -print0 2>/dev/null)

        while IFS= read -r -d '' f; do
            pre_src_targets+=("${f}")
        done < <(find "${CHD_TEST_SCAN_ROOT}" "${CHD_TEST_DEPTH_ARGS[@]+"${CHD_TEST_DEPTH_ARGS[@]}"}" -type f \( -iname '*.cue' -o -iname '*.iso' \) -print0 2>/dev/null)
    fi

    # Snapshot ALL pre-existing .cue/.bin/.iso in scan_root so cleanup NEVER touches pre-existing user files
    while IFS= read -r -d '' f; do
        CHD_TEST_PRE_SRC_SET["${f}"]=1
    done < <(find "${CHD_TEST_SCAN_ROOT}" "${CHD_TEST_DEPTH_ARGS[@]+"${CHD_TEST_DEPTH_ARGS[@]}"}" -type f \( -iname '*.cue' -o -iname '*.bin' -o -iname '*.iso' \) -print0 2>/dev/null)

    if [[ "${#pre_chds[@]}" -eq 0 && "${#pre_src_targets[@]}" -eq 0 ]]; then
        echo "ERROR: No .chd, .cue, or .iso files found in '${target_path}'." >&2
        exit 1
    fi

    # Acquire FPGA lock only if FPGA is enabled and at least one non-sw mode will run
    CHD_TEST_NEEDS_FPGA=0
    if [[ "${USE_FPGA}" -eq 1 ]]; then
        for m in "${modes[@]}"; do
            [[ "${m}" != "sw" ]] && CHD_TEST_NEEDS_FPGA=1
        done
    fi
    if [[ "${CHD_TEST_NEEDS_FPGA}" -eq 1 && -x "${PROBE_BIN}" && -f "${RBF_PATH}" ]]; then
        acquire_busy_lock
    fi

    CHD_TEST_TMPDIR="$(mktemp -d "${TMPDIR:-/tmp}/chd_test.XXXXXX")"
    CHD_TEST_BAK_SUFFIX=".chdtest_orig.$$"
    CHD_TEST_BACKED_UP_CHDS=()
    CHD_TEST_DID_EXTRACT=0
    CHD_TEST_CONV_TARGET="${target_path}"
    CHD_TEST_RECURSIVE="${recursive}"
    CHD_TEST_USER_DELETE="${user_delete}"
    CHD_TEST_CLEANUP_DONE=0

    chd_test_cleanup() {
        local rc=$?
        [[ "${CHD_TEST_CLEANUP_DONE:-0}" -eq 1 ]] && return
        CHD_TEST_CLEANUP_DONE=1
        printf '\033[?25h\033[0m' 2>/dev/null || true

        # 1. Restore any backed-up original .chd files untouched
        local restored=0
        for orig in "${CHD_TEST_BACKED_UP_CHDS[@]+"${CHD_TEST_BACKED_UP_CHDS[@]}"}"; do
            local bak="${orig}${CHD_TEST_BAK_SUFFIX}"
            if [[ -f "${bak}" ]]; then
                mv -f "${bak}" "${orig}" && restored=$((restored + 1))
            fi
        done

        # 2. If started from .cue/.bin (no original .chd) and user did NOT pass --delete,
        #    remove newly generated benchmark .chd files so benchmark is 100% non-destructive
        if [[ "${#CHD_TEST_BACKED_UP_CHDS[@]}" -eq 0 && "${CHD_TEST_USER_DELETE}" -eq 0 ]]; then
            while IFS= read -r -d '' f; do
                if [[ -z "${CHD_TEST_PRE_CHD_SET["${f}"]+x}" ]]; then
                    rm -f "${f}" 2>/dev/null || true
                fi
            done < <(find "${CHD_TEST_SCAN_ROOT}" "${CHD_TEST_DEPTH_ARGS[@]+"${CHD_TEST_DEPTH_ARGS[@]}"}" -type f -iname '*.chd' -print0 2>/dev/null)
        fi

        # 3. Remove ONLY .cue/.bin/.iso files created by our --extract step
        local removed_ext=0
        if [[ "${CHD_TEST_DID_EXTRACT}" -eq 1 ]]; then
            while IFS= read -r -d '' f; do
                if [[ -z "${CHD_TEST_PRE_SRC_SET["${f}"]+x}" ]]; then
                    rm -f "${f}" 2>/dev/null && removed_ext=$((removed_ext + 1))
                fi
            done < <(find "${CHD_TEST_SCAN_ROOT}" "${CHD_TEST_DEPTH_ARGS[@]+"${CHD_TEST_DEPTH_ARGS[@]}"}" -type f \( -iname '*.cue' -o -iname '*.bin' -o -iname '*.iso' \) -print0 2>/dev/null)
        fi

        # 4. If user explicitly passed --delete on a folder that already had .cue/.bin, run verified --delete-existing
        if [[ "${CHD_TEST_USER_DELETE}" -eq 1 && "${CHD_TEST_DID_EXTRACT}" -eq 0 && "${rc}" -eq 0 ]]; then
            local del_args=(--cli "${CHD_TEST_CONV_TARGET}" --delete-existing)
            [[ "${CHD_TEST_RECURSIVE}" -eq 0 ]] && del_args+=(--no-recursive)
            [[ "${CHD_TEST_NEEDS_FPGA}" -eq 0 ]] && del_args+=(--sw)
            "${APP_BIN}" "${del_args[@]}" || true
        fi

        if [[ "${restored}" -gt 0 || "${removed_ext}" -gt 0 ]]; then
            echo "[OK] Cleanup complete: restored ${restored} original .chd file(s), removed ${removed_ext} extracted temp file(s)."
        elif [[ "${#CHD_TEST_BACKED_UP_CHDS[@]}" -eq 0 && "${CHD_TEST_USER_DELETE}" -eq 0 ]]; then
            echo "[OK] Cleanup complete: removed temporary benchmark .chd file(s) and preserved original source files."
        fi

        rm -rf "${CHD_TEST_TMPDIR}" 2>/dev/null || true

        if [[ "${LOCK_HELD}" -eq 1 && "${KEEP_CORE}" -eq 0 && -f "${MENU_RBF}" ]]; then
            if [[ "${FORCE_RESTORE_MENU}" -eq 1 || "${AUTO_LOADED_FPGA}" -eq 1 || "${CHD_TEST_NEEDS_FPGA}" -eq 1 ]]; then
                restore_mister_menu
            fi
        fi
        release_busy_lock
    }
    trap chd_test_cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM

    local label
    label="$(basename "${target_path}")"
    echo "===================================================================="
    echo "  MiSTer CHD Benchmark Suite (--test)"
    echo "  Target   : ${target_path} (recursive=$([[ ${recursive} -eq 1 ]] && echo yes || echo no))"
    echo "  Modes    : ${modes[*]}"
    if [[ "${#pre_chds[@]}" -gt 0 ]]; then
        local orig_mib
        orig_mib="$(awk -v b="${orig_chd_bytes}" 'BEGIN { printf "%.2f", b / 1048576.0 }')"
        echo "  Baseline : ${#pre_chds[@]} existing .chd (${orig_mib} MiB) — backed up & restored untouched"
    else
        echo "  Baseline : ${#pre_src_targets[@]} source disc(s) (.cue/.iso) — non-destructive"
    fi
    echo "===================================================================="

    local rows=()
    local raw_disc_mib=""

    # Step 1: Extract if we started from .chd without pre-existing .cue/.iso
    if [[ "${#pre_chds[@]}" -gt 0 && "${#pre_src_targets[@]}" -eq 0 ]]; then
        echo
        echo ">>> [STEP 1] Extracting .chd -> .cue/.bin for compression testing..."
        if [[ "${CHD_TEST_NEEDS_FPGA}" -eq 1 ]]; then
            ensure_fpga_variant 0
        fi
        CHD_TEST_DID_EXTRACT=1
        local ext_log="${CHD_TEST_TMPDIR}/extract.log"
        local ext_args=(--extract "${target_path}" --overwrite)
        [[ "${recursive}" -eq 0 ]] && ext_args+=(--no-recursive)
        [[ "${CHD_TEST_NEEDS_FPGA}" -eq 0 ]] && ext_args+=(--sw)
        set +e
        "${APP_BIN}" "${ext_args[@]}" 2>&1 | tee "${ext_log}"
        local ext_rc="${PIPESTATUS[0]}"
        set -e
        if [[ "${ext_rc}" -ne 0 ]]; then
            echo "ERROR: Extraction step failed (rc=${ext_rc}). Aborting --test." >&2
            exit "${ext_rc}"
        fi

        local e_in e_out e_rat e_spd e_conv e_ver e_wall e_bn
        IFS=$'\t' read -r e_in e_out e_rat e_spd e_conv e_ver e_wall e_bn < <(parse_telemetry_log "${ext_log}")
        local e_out_disp="${e_out}"
        [[ "${e_out}" != "ERR" && -n "${e_out}" ]] && e_out_disp="${e_out} MiB"
        rows+=("extract|${e_out_disp}|${e_rat}|—|${e_spd}|${e_conv}|—|${e_wall}|${e_bn}")

        # If target_path was a single .chd file, point conversion at the extracted .cue/.iso
        if [[ "${is_single_file}" -eq 1 ]]; then
            while IFS= read -r -d '' f; do
                if [[ -z "${CHD_TEST_PRE_SRC_SET["${f}"]+x}" ]]; then
                    CHD_TEST_CONV_TARGET="${f}"
                    break
                fi
            done < <(find "${CHD_TEST_SCAN_ROOT}" -maxdepth 1 -type f \( -iname '*.cue' -o -iname '*.iso' \) -print0 2>/dev/null)
            if [[ "${CHD_TEST_CONV_TARGET}" == "${target_path}" ]]; then
                local stem="${target_path%.*}"
                if [[ -f "${stem}.cue" ]]; then
                    CHD_TEST_CONV_TARGET="${stem}.cue"
                elif [[ -f "${stem}.iso" ]]; then
                    CHD_TEST_CONV_TARGET="${stem}.iso"
                fi
            fi
        fi
    fi

    # Step 2: Back up any pre-existing .chd files (instant same-FS rename) before running compression modes
    for orig in "${pre_chds[@]+"${pre_chds[@]}"}"; do
        mv -f "${orig}" "${orig}${CHD_TEST_BAK_SUFFIX}"
        CHD_TEST_BACKED_UP_CHDS+=("${orig}")
    done

    # Step 3: Run each requested compression mode
    local step_num=1
    local total_modes="${#modes[@]}"
    local baseline_mib=""
    local baseline_label=""
    for m in "${modes[@]}"; do
        echo
        echo ">>> [TEST ${step_num}/${total_modes}] Mode: ${m}"
        local mode_args=()
        local want_sdram=0
        case "${m}" in
            fast)     mode_args=(--fast) ;;
            high)     mode_args=(--high) ;;
            ultra)    mode_args=(--ultra); want_sdram=1 ;;
            hybrid)   mode_args=(--hybrid) ;;
            archival) mode_args=(--archival) ;;
            max)      mode_args=(--max) ;;
            sw)       mode_args=(--sw) ;;
            l*)       mode_args=(--level "${m#l}") ;;
        esac

        if [[ "${m}" != "sw" && "${USE_FPGA}" -eq 1 ]]; then
            ensure_fpga_variant "${want_sdram}"
        fi
        if [[ "${USE_FPGA}" -eq 0 && "${m}" != "sw" ]]; then
            mode_args+=(--sw)
        fi

        local mlog="${CHD_TEST_TMPDIR}/mode_${step_num}_${m}.log"
        local run_args=(--cli "${CHD_TEST_CONV_TARGET}" --overwrite "${mode_args[@]}")
        [[ "${recursive}" -eq 0 ]] && run_args+=(--no-recursive)
        if [[ "${#extra_flags[@]}" -gt 0 ]]; then
            run_args+=("${extra_flags[@]}")
        fi

        set +e
        "${APP_BIN}" "${run_args[@]}" 2>&1 | tee "${mlog}"
        local mrc="${PIPESTATUS[0]}"
        set -e

        local display_mode="${m}"
        if [[ "${m}" == "ultra" ]] && grep -q "Ultra SDRAM unavailable" "${mlog}" 2>/dev/null; then
            display_mode="ultra (no SDRAM -> high)"
        fi

        if [[ "${mrc}" -ne 0 ]]; then
            rows+=("${display_mode}|FAILED|—|—|—|—|—|—|exit ${mrc}")
        else
            local t_raw t_out t_rat t_spd t_conv t_ver t_wall t_bn
            IFS=$'\t' read -r t_raw t_out t_rat t_spd t_conv t_ver t_wall t_bn < <(parse_telemetry_log "${mlog}")
            if [[ -z "${raw_disc_mib}" && "${t_raw}" != "ERR" && -n "${t_raw}" ]]; then
                raw_disc_mib="${t_raw}"
            fi
            local delta="—"
            local t_out_disp="${t_out}"
            if [[ "${t_out}" != "ERR" && -n "${t_out}" ]]; then
                t_out_disp="${t_out} MiB"
                if [[ "${orig_chd_bytes}" -gt 0 ]]; then
                    delta="$(awk -v o="${t_out}" -v b="${orig_chd_bytes}" 'BEGIN { d = o - (b / 1048576.0); printf "%+.2f MiB", d }')"
                elif [[ -z "${baseline_mib}" ]]; then
                    baseline_mib="${t_out}"
                    baseline_label="${m}"
                    delta="baseline"
                else
                    delta="$(awk -v o="${t_out}" -v b="${baseline_mib}" 'BEGIN { printf "%+.2f MiB", o - b }')"
                fi
            fi
            rows+=("${display_mode}|${t_out_disp}|${t_rat}|${delta}|${t_spd}|${t_conv}|${t_ver}|${t_wall}|${t_bn}")
        fi
        step_num=$((step_num + 1))
    done

    # Step 4: Print copy-paste-ready Markdown benchmark summary table
    echo
    echo "===================================================================="
    echo "  CHD Benchmark Summary: ${label}${raw_disc_mib:+ (${raw_disc_mib} MiB raw)}"
    echo "===================================================================="
    if [[ "${orig_chd_bytes}" -gt 0 ]]; then
        local orig_mib orig_rat="—"
        orig_mib="$(awk -v b="${orig_chd_bytes}" 'BEGIN { printf "%.2f", b / 1048576.0 }')"
        if [[ -n "${raw_disc_mib}" ]]; then
            orig_rat="$(awk -v b="${orig_chd_bytes}" -v r="${raw_disc_mib}" 'BEGIN { if (r > 0) printf "%.1f%%", 100.0 * (b / 1048576.0) / r; else print "—"; }')"
        fi
        echo "| Mode | Output Size | Ratio | vs. Orig .chd | Speed | Conv | Verify | Wall | Bottleneck |"
        echo "| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |"
        echo "| **Orig \`.chd\`** | ${orig_mib} MiB | ${orig_rat} | baseline | — | — | — | — | — |"
    else
        local delta_hdr="Delta"
        [[ -n "${baseline_label}" ]] && delta_hdr="vs. ${baseline_label}"
        echo "| Mode | Output Size | Ratio | ${delta_hdr} | Speed | Conv | Verify | Wall | Bottleneck |"
        echo "| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |"
    fi
    for r in "${rows[@]}"; do
        IFS='|' read -r c1 c2 c3 c4 c5 c6 c7 c8 c9 <<< "${r}"
        echo "| \`${c1}\` | ${c2} | ${c3} | ${c4} | ${c5} | ${c6} | ${c7} | ${c8} | ${c9} |"
    done
    echo "===================================================================="
}

# Parse launcher-specific flags (--restore-menu / --keep-core / --chd-test) and inspect mode
USE_FPGA=1
WANT_SDRAM_RBF=0
EXPECT_COMP_VAL=0
EXPECT_TEST_MODES=0
EXPECT_EXTRA_VAL=0
IS_CLI=0
IS_CHD_TEST=0
TEST_MODES="fast,high,ultra,sw"
TEST_TARGET=""
TEST_RECURSIVE=1
TEST_DELETE=0
TEST_EXTRA_FLAGS=()
HAS_UI_PAGE=0
FORCE_RESTORE_MENU=0
KEEP_CORE=0
AUTO_LOADED_FPGA=0
PASS_ARGS=()

for arg in "$@"; do
    if [[ "${EXPECT_TEST_MODES}" -eq 1 ]]; then
        EXPECT_TEST_MODES=0
        TEST_MODES="${arg}"
        continue
    fi
    if [[ "${EXPECT_EXTRA_VAL}" -eq 1 ]]; then
        EXPECT_EXTRA_VAL=0
        TEST_EXTRA_FLAGS+=("${arg}")
        PASS_ARGS+=("${arg}")
        continue
    fi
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
        --test|--chd-test)
            IS_CHD_TEST=1
            IS_CLI=1
            ;;
        --test-modes)
            EXPECT_TEST_MODES=1
            ;;
        --test-modes=*)
            TEST_MODES="${arg#--test-modes=}"
            ;;
        -h|--help)
            usage_converter
            exit 0
            ;;
        -V|--version|--license)
            print_version
            exit 0
            ;;
        --no-recursive)
            TEST_RECURSIVE=0
            PASS_ARGS+=("${arg}")
            ;;
        -r|--recursive)
            TEST_RECURSIVE=1
            PASS_ARGS+=("${arg}")
            ;;
        --delete)
            TEST_DELETE=1
            PASS_ARGS+=("${arg}")
            ;;
        --audio|--hunk-frames)
            EXPECT_EXTRA_VAL=1
            TEST_EXTRA_FLAGS+=("${arg}")
            PASS_ARGS+=("${arg}")
            ;;
        --no-verify)
            TEST_EXTRA_FLAGS+=("${arg}")
            PASS_ARGS+=("${arg}")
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
            if [[ "${arg}" != -* && -z "${TEST_TARGET}" ]]; then
                TEST_TARGET="${arg}"
            fi
            PASS_ARGS+=("${arg}")
            ;;
    esac
done

if [[ "${IS_CHD_TEST}" -eq 1 ]]; then
    run_chd_test "${TEST_TARGET}" "${TEST_MODES}" "${TEST_RECURSIVE}" "${TEST_DELETE}" "${TEST_EXTRA_FLAGS[@]+"${TEST_EXTRA_FLAGS[@]}"}"
    exit 0
fi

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
            restore_mister_menu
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
                wait_for_fpga "${PROBE_REQ_FLAG}" || wait_for_fpga || true
            fi
        fi
    fi
fi

# Launch interactive TUI or pass CLI flags directly to mister-chd-accel
"${APP_BIN}" "${PASS_ARGS[@]+"${PASS_ARGS[@]}"}"
