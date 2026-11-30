#!/usr/bin/env bash
# =============================================================================
# chd_watcher.sh — Optional Background Core Watcher for `_Utility -> chd_accel`
# Installed to: /media/fat/Scripts/.chd_accel/chd_watcher.sh
#
# Purpose:
#   When a user loads `_Utility -> chd_accel` directly from the MiSTer Core Menu
#   (without going through Scripts), this lightweight background watcher wakes up
#   `mister-chd-accel --ui-home --core-daemon` so the Neutral HDMI Home UI and
#   Core OSD P1/P2 sub-menu triggers (`Start Disc Rip` / `Start Batch Convert`)
#   work automatically.
#
#   Uses ~0% CPU when idle (checks /tmp/CORENAME once per second using bash
#   built-ins) and immediately yields whenever `chd_converter.sh`, `chd_ripper.sh`,
#   or another MiSTer core is active.
#
# How to disable or uninstall:
#   1) Clean uninstall (removes hook from user-startup.sh and stops daemon):
#        /media/fat/Scripts/.chd_accel/chd_watcher.sh --uninstall
#   2) Temporary pause without editing user-startup.sh:
#        touch /media/fat/Scripts/.chd_accel/disable_watcher
#   3) Manual removal:
#        Delete the `mister-chd-accel watcher` block from /media/fat/linux/user-startup.sh
# =============================================================================
set -euo pipefail

ASSET_DIR="/media/fat/Scripts/.chd_accel"
APP_BIN="${ASSET_DIR}/mister-chd-accel"
PROBE_BIN="${ASSET_DIR}/chd_probe"
DISABLE_FLAG="${ASSET_DIR}/disable_watcher"
STARTUP_FILE="/media/fat/linux/user-startup.sh"
CORENAME_FILE="/tmp/CORENAME"
BUSY_FLAG="/var/run/chd_accel.busy"
LOCK_FILE="/var/run/chd_accel.lock"
WATCHER_PID_FILE="/var/run/chd_watcher.pid"
WATCHER_LOCK_FILE="/var/run/chd_watcher.lock"
DAEMON_PID_FILE="/var/run/chd_daemon.pid"

BEGIN_MARK="# BEGIN mister-chd-accel watcher"
END_MARK="# END mister-chd-accel watcher"

usage() {
    cat <<EOF
Usage: $0 [--daemon|--start|--stop|--status|--install|--uninstall]

  --daemon     Run the foreground watcher loop (invoked by --start)
  --start      Start the watcher in the background if not already running
  --stop       Stop any running watcher and core-daemon instance
  --status     Show watcher installation and runtime status
  --install    Add startup hook to ${STARTUP_FILE} and start the watcher
  --uninstall  Remove startup hook from ${STARTUP_FILE} and stop the watcher
EOF
}

pid_alive() {
    local pf="$1"
    if [[ -f "${pf}" ]]; then
        local p
        p="$(cat "${pf}" 2>/dev/null || true)"
        if [[ -n "${p}" ]] && kill -0 "${p}" 2>/dev/null; then
            return 0
        fi
    fi
    return 1
}

stop_watcher() {
    if pid_alive "${WATCHER_PID_FILE}"; then
        local wp
        wp="$(cat "${WATCHER_PID_FILE}")"
        kill -TERM "${wp}" 2>/dev/null || true
    fi
    # Also clean up any stray watcher instances (e.g. from older versions)
    for p in $(ps w | awk '/chd_watcher\.sh --daemon/ && !/awk/ {print $1}'); do
        [[ "${p}" != "$$" ]] && kill -TERM "${p}" 2>/dev/null || true
    done
    if pid_alive "${DAEMON_PID_FILE}"; then
        local dp
        dp="$(cat "${DAEMON_PID_FILE}")"
        kill -TERM "${dp}" 2>/dev/null || true
    fi
    # Never unlink ${WATCHER_LOCK_FILE}: unlinking an active flock file breaks mutual exclusion
    rm -f "${WATCHER_PID_FILE}" "${DAEMON_PID_FILE}" 2>/dev/null || true
}

run_daemon() {
    # Atomic single-instance lock so parallel --start calls can never spawn duplicates
    exec 9>"${WATCHER_LOCK_FILE}"
    if ! flock -n 9 2>/dev/null; then
        exit 0
    fi

    printf '%s\n' "$$" > "${WATCHER_PID_FILE}"
    cleanup() {
        if pid_alive "${DAEMON_PID_FILE}"; then
            kill -TERM "$(cat "${DAEMON_PID_FILE}")" 2>/dev/null || true
        fi
        rm -f "${DAEMON_PID_FILE}" "${WATCHER_PID_FILE}" 2>/dev/null || true
    }
    trap cleanup EXIT INT TERM

    while true; do
        if [[ -f "${DISABLE_FLAG}" ]]; then
            sleep 2
            continue
        fi
        if [[ -f "${BUSY_FLAG}" ]]; then
            sleep 1
            continue
        fi
        if [[ -f "${LOCK_FILE}" ]] && ! flock -n "${LOCK_FILE}" true 2>/dev/null; then
            sleep 1
            continue
        fi

        local corename=""
        if [[ -r "${CORENAME_FILE}" ]]; then
            IFS= read -r corename < "${CORENAME_FILE}" 2>/dev/null || corename=""
            corename="${corename%$'\r'}"
        fi

        if [[ "${corename}" == "CHDAccel" && -x "${APP_BIN}" && -x "${PROBE_BIN}" ]]; then
            if "${PROBE_BIN}" --quiet 2>/dev/null; then
                # Double-check lock right before launching
                if [[ ! -f "${BUSY_FLAG}" && ! -f "${DISABLE_FLAG}" ]]; then
                    "${APP_BIN}" --ui-home --core-daemon </dev/null >/dev/null 2>&1 &
                    local dpid=$!
                    printf '%s\n' "${dpid}" > "${DAEMON_PID_FILE}"
                    wait "${dpid}" 2>/dev/null || true
                    rm -f "${DAEMON_PID_FILE}" 2>/dev/null || true
                fi
            fi
        fi

        sleep 1
    done
}

start_background() {
    if pid_alive "${WATCHER_PID_FILE}"; then
        return 0
    fi
    nohup "$0" --daemon </dev/null >/dev/null 2>&1 &
}

remove_startup_block() {
    if [[ ! -f "${STARTUP_FILE}" ]]; then
        return 0
    fi
    # Never touch user-startup.sh if our marker is not present
    if ! grep -qF "${BEGIN_MARK}" "${STARTUP_FILE}"; then
        return 0
    fi
    local tmp
    tmp="$(mktemp "${STARTUP_FILE}.chd_tmp.XXXXXX")" || return 1
    if awk -v b="${BEGIN_MARK}" -v e="${END_MARK}" '
        {
            line = $0
            sub(/\r$/, "", line)
        }
        index(line, b) == 1 { skip=1; next }
        index(line, e) == 1 { skip=0; next }
        !skip { print }
    ' "${STARTUP_FILE}" > "${tmp}"; then
        mv "${tmp}" "${STARTUP_FILE}"
    else
        rm -f "${tmp}" 2>/dev/null || true
        return 1
    fi
}

install_watcher() {
    mkdir -p "$(dirname "${STARTUP_FILE}")"
    local hook_line="[ -x ${ASSET_DIR}/chd_watcher.sh ] && ${ASSET_DIR}/chd_watcher.sh --start >/dev/null 2>&1 &"

    if [[ ! -f "${STARTUP_FILE}" ]]; then
        printf '#!/bin/sh\n' > "${STARTUP_FILE}"
    fi

    # Only modify user-startup.sh if our exact hook isn't already installed
    if ! grep -qF "${hook_line}" "${STARTUP_FILE}"; then
        # Clean up any older version of our marked block first (no-op if absent)
        remove_startup_block

        # Ensure existing file ends with a newline before appending so we never
        # concatenate onto the user's last command (e.g., SSH key setup).
        if [[ -s "${STARTUP_FILE}" ]] && [[ -n "$(tail -c 1 "${STARTUP_FILE}" | tr -d '\n')" ]]; then
            printf '\n' >> "${STARTUP_FILE}"
        fi

        cat >> "${STARTUP_FILE}" <<EOF
${BEGIN_MARK} (remove these 3 lines or run chd_watcher.sh --uninstall to disable)
${hook_line}
${END_MARK}
EOF
    fi
    chmod +x "${STARTUP_FILE}" 2>/dev/null || true

    if [[ -f "${DISABLE_FLAG}" ]]; then
        echo "[INFO] Watcher hook installed in ${STARTUP_FILE}, but ${DISABLE_FLAG} exists (paused)."
    else
        start_background
        echo "[OK] Appended watcher hook to ${STARTUP_FILE} (preserving existing contents) and started background watcher."
    fi
}

uninstall_watcher() {
    stop_watcher
    remove_startup_block
    echo "[OK] Removed watcher from ${STARTUP_FILE} and stopped background watcher."
}

show_status() {
    local hooked="NO"
    if [[ -f "${STARTUP_FILE}" ]] && grep -qF "${BEGIN_MARK}" "${STARTUP_FILE}"; then
        hooked="YES"
    fi
    local disabled="NO"
    [[ -f "${DISABLE_FLAG}" ]] && disabled="YES (${DISABLE_FLAG})"
    local running="NO"
    if pid_alive "${WATCHER_PID_FILE}"; then
        running="YES (PID $(cat "${WATCHER_PID_FILE}"))"
    fi
    local active="NO"
    if pid_alive "${DAEMON_PID_FILE}"; then
        active="YES (PID $(cat "${DAEMON_PID_FILE}"))"
    fi

    echo "mister-chd-accel Core Watcher Status:"
    echo "  user-startup.sh hook : ${hooked}"
    echo "  disable_watcher flag : ${disabled}"
    echo "  Watcher process      : ${running}"
    echo "  Active HDMI UI       : ${active}"
}

case "${1:---daemon}" in
    --daemon)    run_daemon ;;
    --start)     start_background ;;
    --stop)      stop_watcher ;;
    --status)    show_status ;;
    --install)   install_watcher ;;
    --uninstall) uninstall_watcher ;;
    -h|--help)   usage ;;
    *)
        echo "Unknown option: $1" >&2
        usage >&2
        exit 2
        ;;
esac
