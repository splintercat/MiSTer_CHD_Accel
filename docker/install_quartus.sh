#!/usr/bin/env bash
# =============================================================================
# install_quartus.sh - Unattended Quartus Prime Lite 17.0.2 installer wrapper
# Runs inside Docker build (invoked via BuildKit bind mount; leaves 0 bytes
# of installers or scripts in the final image).
#
# Handles two known Linux 6.x / modern Docker bugs in BitRock InstallBuilder 17:
#   1. Modern Docker NOFILE=1073741816 causing 1B-iteration close-FD loops
#      -> fixed via `ulimit -n 4096`.
#   2. BitRock 17.0 exit-teardown futex deadlock after extraction finishes
#      -> cleanly detected and reaped ONLY after completion markers + 30s of
#         zero CPU/disk activity, followed by strict `quartus_sh --version` &
#         Cyclone V verification.
# =============================================================================
set -euo pipefail

QUARTUS_DIR="${QUARTUS_DIR:-/opt/intelFPGA_lite/17.0}"
INSTALLERS_DIR="/installers"
STAGE_DIR="/tmp/qinstall"

BASE_RUN="QuartusLiteSetup-17.0.0.595-linux.run"
DEV_QDZ="cyclonev-17.0.0.595.qdz"
UPD_RUN="QuartusSetup-17.0.2.602-linux.run"

# Prevent 1B-FD close() loop in BitRock InstallBuilder
ulimit -n 4096

for f in "${BASE_RUN}" "${DEV_QDZ}" "${UPD_RUN}"; do
    if [[ ! -f "${INSTALLERS_DIR}/${f}" ]]; then
        echo "ERROR: Missing required installer file: docker/installers/${f}" >&2
        echo "See docker/installers/README.md for download instructions." >&2
        exit 1
    fi
done

sum_proc_ticks() {
    local pid="$1"
    # Safe under `set -o pipefail`: if the process exits mid-poll, return 0
    ( cat /proc/"${pid}"/task/*/stat 2>/dev/null || true ) \
        | sed 's/.*) //' \
        | awk '{s += $12 + $13} END {print s + 0}'
}

has_child_procs() {
    local pid="$1"
    # Pure /proc check (no procps/pgrep required in minimal ubuntu:18.04)
    awk -v p="${pid}" '{sub(/.*\) /, ""); if ($2 == p) print FILENAME}' /proc/[0-9]*/stat 2>/dev/null || true
}

check_base_ready() {
    [[ -x "${QUARTUS_DIR}/quartus/bin/quartus_sh" ]] \
        && [[ -d "${QUARTUS_DIR}/uninstall" ]] \
        && [[ -d "${QUARTUS_DIR}/quartus/common/devinfo/cyclonev" ]]
}

check_update_ready() {
    [[ -x "${QUARTUS_DIR}/quartus/bin/quartus_sh" ]] \
        && "${QUARTUS_DIR}/quartus/bin/quartus_sh" --version 2>/dev/null | grep -q "17\.0\.2"
}

run_bitrock_installer() {
    local label="$1"
    local ready_fn="$2"
    shift 2

    echo ">>> ${label}..."
    "$@" < /dev/null &
    local inst_pid=$!

    local prev_ticks="-1"
    local prev_kb="-1"
    local idle_polls=0
    local reaped=0

    while kill -0 "${inst_pid}" 2>/dev/null; do
        sleep 10
        kill -0 "${inst_pid}" 2>/dev/null || break

        local cur_ticks cur_kb cur_hr has_children
        cur_ticks="$(sum_proc_ticks "${inst_pid}")"
        cur_kb="$( (du -sk "${QUARTUS_DIR}" 2>/dev/null || true) | awk 'NR==1 {print $1+0}' )"
        cur_kb="${cur_kb:-0}"
        cur_hr="$( (du -sh "${QUARTUS_DIR}" 2>/dev/null || true) | awk 'NR==1 {print $1}' )"
        cur_hr="${cur_hr:-0}"
        has_children="$(has_child_procs "${inst_pid}")"

        # If process exited while we were polling, break cleanly and wait for its real rc
        kill -0 "${inst_pid}" 2>/dev/null || break

        echo "    [progress] installed=${cur_hr} cpu_ticks=${cur_ticks} idle_polls=${idle_polls}"

        if [[ -z "${has_children}" ]] \
            && [[ "${cur_ticks}" == "${prev_ticks}" ]] \
            && [[ "${cur_kb}" == "${prev_kb}" ]] \
            && "${ready_fn}"; then
            idle_polls=$((idle_polls + 1))
            if [[ "${idle_polls}" -ge 3 ]]; then
                echo ">>> Detected BitRock post-install futex deadlock (30s idle after completion); terminating wrapper PID ${inst_pid}..."
                kill -TERM "${inst_pid}" 2>/dev/null || true
                sleep 2
                kill -KILL "${inst_pid}" 2>/dev/null || true
                wait "${inst_pid}" 2>/dev/null || true
                reaped=1
                break
            fi
        else
            idle_polls=0
        fi

        prev_ticks="${cur_ticks}"
        prev_kb="${cur_kb}"
    done

    if [[ "${reaped}" -eq 0 ]]; then
        local rc=0
        wait "${inst_pid}" || rc=$?
        if [[ "${rc}" -ne 0 ]]; then
            echo "ERROR: ${label} exited with code ${rc}" >&2
            echo "=== Recent installer logs (if any) ===" >&2
            tail -n 40 /tmp/installbuilder_installer*.log "${QUARTUS_DIR}/logs"/* 2>/dev/null || true
            return "${rc}"
        fi
        echo ">>> ${label} exited cleanly."
    fi
}

cleanup() {
    rm -rf "${STAGE_DIR}"
}
trap cleanup EXIT

mkdir -p "${STAGE_DIR}"

# -----------------------------------------------------------------------------
# Step 1: Base Quartus Prime Lite 17.0.0.595 + Cyclone V Device Support
# -----------------------------------------------------------------------------
cp "${INSTALLERS_DIR}/${BASE_RUN}" "${INSTALLERS_DIR}/${DEV_QDZ}" "${STAGE_DIR}/"
chmod +x "${STAGE_DIR}/${BASE_RUN}"

run_bitrock_installer \
    "Installing Quartus Prime Lite 17.0.0.595 (Cyclone V)" \
    check_base_ready \
    "${STAGE_DIR}/${BASE_RUN}" \
        --mode unattended \
        --unattendedmodeui none \
        --installdir "${QUARTUS_DIR}" \
        --disable-components quartus_help,modelsim_ase,modelsim_ae,arria_lite,cyclone,cyclone10lp,max,max10,quartus_update

# Strict functional verification of Step 1
echo ">>> Verifying base Quartus 17.0.0 + Cyclone V installation..."
"${QUARTUS_DIR}/quartus/bin/quartus_sh" --version
if ! "${QUARTUS_DIR}/quartus/bin/quartus_sh" --version | grep -q "17\.0\.0"; then
    echo "ERROR: Base Quartus 17.0.0 verification failed!" >&2
    exit 1
fi
if [[ ! -d "${QUARTUS_DIR}/quartus/common/devinfo/cyclonev" ]]; then
    echo "ERROR: Cyclone V device support missing after base install!" >&2
    exit 1
fi

# Free ~3.2 GB in /tmp before staging the 17.0.2 update
rm -f "${STAGE_DIR}/${BASE_RUN}" "${STAGE_DIR}/${DEV_QDZ}"

# -----------------------------------------------------------------------------
# Step 2: Quartus Prime 17.0.2.602 Update Patch
# -----------------------------------------------------------------------------
cp "${INSTALLERS_DIR}/${UPD_RUN}" "${STAGE_DIR}/"
chmod +x "${STAGE_DIR}/${UPD_RUN}"

run_bitrock_installer \
    "Applying Quartus Prime 17.0.2.602 Update" \
    check_update_ready \
    "${STAGE_DIR}/${UPD_RUN}" \
        --mode unattended \
        --unattendedmodeui none \
        --installdir "${QUARTUS_DIR}"

# Strict functional verification of Step 2
echo ">>> Verifying Quartus 17.0.2.602 installation..."
"${QUARTUS_DIR}/quartus/bin/quartus_sh" --version
if ! "${QUARTUS_DIR}/quartus/bin/quartus_sh" --version | grep -q "17\.0\.2"; then
    echo "ERROR: Quartus 17.0.2 update verification failed!" >&2
    exit 1
fi

# Remove uninstaller & logs to keep image lean
rm -rf "${STAGE_DIR}" "${QUARTUS_DIR}/uninstall" "${QUARTUS_DIR}/logs"
echo ">>> Quartus Prime Lite 17.0.2.602 installed and verified ($(du -sh "${QUARTUS_DIR}" | awk '{print $1}'))."
