#!/usr/bin/env bash
# =============================================================================
# build.sh - Docker-powered build & deploy script for mister-chd-accel
# Host OS: Debian / Ubuntu / Linux Mint (or any Linux with Docker Engine + BuildKit)
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

IMAGE_NAME="${MISTER_CHD_IMAGE:-mister-chd-accel-toolchain:quartus-17.0.2}"
INSTALLER_DIR="${REPO_ROOT}/docker/installers"
REQUIRED_INSTALLERS=(
    "QuartusLiteSetup-17.0.0.595-linux.run:99ccfb15962febceba64de2dc9b28c47e5a3b8df"
    "cyclonev-17.0.0.595.qdz:2198dedb99866f38d43ff6c029d4bd668e2bbb59"
    "QuartusSetup-17.0.2.602-linux.run:cdc0389947ba6d3fb3206ac9840549c9fb38b093"
)

# Color helpers (disabled if not a tty)
if [[ -t 1 ]]; then
    C_INFO='\033[1;34m'
    C_OK='\033[1;32m'
    C_WARN='\033[1;33m'
    C_ERR='\033[1;31m'
    C_RST='\033[0m'
else
    C_INFO=''; C_OK=''; C_WARN=''; C_ERR=''; C_RST=''
fi

info() { printf "${C_INFO}[INFO]${C_RST} %s\n" "$*"; }
ok()   { printf "${C_OK}[OK]${C_RST} %s\n" "$*"; }
warn() { printf "${C_WARN}[WARN]${C_RST} %s\n" "$*" >&2; }
err()  { printf "${C_ERR}[ERROR]${C_RST} %s\n" "$*" >&2; }

usage() {
    cat <<EOF
Usage: ./scripts/build.sh <command> [args...]

Commands:
  verify-installers     Verify presence and SHA-1 checksums of the 3 Quartus installers in docker/installers/
  image                 Build the self-contained Docker image (Quartus 17.0.2 + ARM GCC + Verilator)
  check                 Verify all tools inside the Docker image (quartus_sh, arm-gcc, verilator, iverilog)
  sim                   Run RTL simulations (Verilator / Icarus Verilog) inside Docker
  arm                   Cross-compile the ARM Linux TUI & host engine inside Docker and stage dist/
  fpga                  Compile the Cyclone V .rbf bitstream with Quartus 17.0.2 inside Docker and stage dist/
  package               Stage compiled binaries, bitstream, and scripts into dist/ (no recompile)
  all                   Run sim, arm, fpga, and stage dist/ bundle for MiSTer
  release               Package dist/ into a MiSTer SD-root release zip (dist/mister-chd-accel-v*.zip)
  clean                 Clean build artifacts (fpga/output_files, sim/obj_dir, sw/build, dist)
  shell                 Open an interactive bash shell inside the Docker container
  run <cmd...>          Run an arbitrary command inside the Docker container
  deploy [opts] <host>  Push dist/ bundle to MiSTer over SSH (auto-detects SSH key/agent or falls back to password)
                          Options: -k/--ssh-key (key/agent only, never prompt for password)
                                   -i <keyfile> (explicit private key), -u <user> (default: root)
                                   --no-watcher (skip installing optional _Utility core watcher in user-startup.sh)

Environment Variables:
  MISTER_CHD_IMAGE      Override Docker image tag (default: ${IMAGE_NAME})
  MISTER_SSH_USER       SSH user for deploy (default: root)
  JOBS                  Parallel build jobs inside container (default: nproc)
EOF
}

require_docker() {
    if ! command -v docker >/dev/null 2>&1; then
        err "Docker is not installed. See docs/HOST_TOOLS_LINUX.md for Debian/Ubuntu/Linux Mint installation steps."
        exit 1
    fi
    if ! docker info >/dev/null 2>&1; then
        err "Cannot connect to Docker daemon. Make sure Docker is running and your user is in the 'docker' group."
        exit 1
    fi
}

require_submodules() {
    local missing=0
    for req in \
        "sw/third_party/zstd/lib/zstd.h" \
        "sw/third_party/libchdr/CMakeLists.txt" \
        "sw/third_party/flac/src/libFLAC/stream_encoder.c"; do
        if [[ ! -f "${REPO_ROOT}/${req}" ]]; then
            missing=1
            break
        fi
    done
    if [[ "${missing}" -ne 0 ]]; then
        err "Missing third-party git submodules under sw/third_party/ (zstd, libchdr, flac)."
        err "Run 'git submodule update --init --recursive' and try again."
        exit 1
    fi
}

require_image() {
    require_docker
    if ! docker image inspect "${IMAGE_NAME}" >/dev/null 2>&1; then
        err "Docker image '${IMAGE_NAME}' not found."
        err "Run './scripts/build.sh image' first to build it."
        exit 1
    fi
}

cmd_verify_installers() {
    local check_sha1="${1:-1}"
    local failed=0

    for entry in "${REQUIRED_INSTALLERS[@]}"; do
        local f="${entry%%:*}"
        local expected_sha1="${entry##*:}"
        local filepath="${INSTALLER_DIR}/${f}"

        if [[ ! -f "${filepath}" ]]; then
            err "Missing required Intel installer: ${filepath}"
            failed=1
            continue
        fi

        if [[ "${check_sha1}" -eq 1 ]]; then
            info "Verifying SHA-1 for ${f}..."
            local actual_sha1
            actual_sha1="$(sha1sum "${filepath}" | awk '{print $1}')"
            if [[ "${actual_sha1}" != "${expected_sha1}" ]]; then
                err "SHA-1 mismatch for ${f}!"
                err "  Expected: ${expected_sha1}"
                err "  Actual:   ${actual_sha1}"
                failed=1
            else
                ok "${f} (SHA-1 OK)"
            fi
        fi
    done

    if [[ "${failed}" -ne 0 ]]; then
        echo
        warn "Sign in to your Intel/Altera account and place the 3 Quartus Prime Lite 17.0.2 files into docker/installers/."
        warn "See README.md or docker/installers/README.md for the exact download links."
        return 1
    fi

    if [[ "${check_sha1}" -eq 1 ]]; then
        ok "All 3 Quartus Prime Lite 17.0.2 installers are present and verified."
    fi
}

cmd_image() {
    require_docker
    cmd_verify_installers 0 || exit 1

    info "Building Docker image '${IMAGE_NAME}' using BuildKit..."
    info "This typically takes 5-15 minutes depending on CPU and SSD speed."
    DOCKER_BUILDKIT=1 docker build \
        --progress=plain \
        --ulimit nofile=65536:65536 \
        -f "${REPO_ROOT}/docker/Dockerfile" \
        -t "${IMAGE_NAME}" \
        "${REPO_ROOT}"

    ok "Built Docker image: ${IMAGE_NAME}"
    info "Run './scripts/build.sh check' to verify the installed toolchain."
}

docker_exec() {
    require_image
    local tty_flags=()
    if [[ -t 0 && -t 1 ]]; then
        tty_flags=(-it)
    fi

    local jobs="${JOBS:-$(nproc)}"

    # Run as host UID:GID so generated .rbf, binaries, and sim artifacts
    # are owned by your Linux host user (never root).
    docker run --rm \
        "${tty_flags[@]}" \
        --ulimit nofile=65536:65536 \
        --user "$(id -u):$(id -g)" \
        -e "JOBS=${jobs}" \
        -v "${REPO_ROOT}:/workspace" \
        -w /workspace \
        "${IMAGE_NAME}" \
        "$@"
}

cmd_check() {
    info "Verifying toolchain inside '${IMAGE_NAME}'..."
    docker_exec bash -c '
        set -e
        echo "=== Quartus Prime ==="
        quartus_sh --version
        echo "=== ARM Cross-Compiler ==="
        arm-linux-gnueabihf-gcc --version | head -n 1
        arm-linux-gnueabihf-g++ --version | head -n 1
        echo "=== RTL Simulation ==="
        verilator --version
        iverilog -V | head -n 1
        echo "=== Reference Compression ==="
        zstd --version
    '
    ok "All container tools are ready."
}

cmd_deploy() {
    local key_only=0
    local install_watcher=1
    local identity_file=""
    local ssh_user="${MISTER_SSH_USER:-root}"
    local target_host=""

    while [[ $# -gt 0 ]]; do
        case "$1" in
            -k|--ssh-key|--no-password)
                key_only=1
                shift
                ;;
            --no-watcher)
                install_watcher=0
                shift
                ;;
            -i|--identity)
                if [[ $# -lt 2 ]]; then
                    err "Option $1 requires a key file path."
                    exit 1
                fi
                identity_file="$2"
                key_only=1
                shift 2
                ;;
            -u|--user)
                if [[ $# -lt 2 ]]; then
                    err "Option $1 requires a username."
                    exit 1
                fi
                ssh_user="$2"
                shift 2
                ;;
            -h|--help)
                cat <<EOF
Usage: ./scripts/build.sh deploy [options] <host-or-ip>

Options:
  -k, --ssh-key, --no-password   Use SSH key / ssh-agent only (never attempt password auth)
  -i, --identity <keyfile>       Use a specific SSH private key (implies --ssh-key)
  -u, --user <user>              SSH username (default: root, or MISTER_SSH_USER)
  --no-watcher                   Do not install/start chd_watcher.sh in /media/fat/linux/user-startup.sh

Note: Without -k, deploy automatically tests ssh-agent / keypair login first and
uses bare SSH transparently if it succeeds, falling back to password login otherwise.
If <host-or-ip> includes user@ (e.g. root@superstation), that user is used as-is.
EOF
                return 0
                ;;
            -*)
                err "Unknown deploy option: $1"
                exit 1
                ;;
            *)
                if [[ -n "${target_host}" ]]; then
                    err "Unexpected extra argument: $1"
                    exit 1
                fi
                target_host="$1"
                shift
                ;;
        esac
    done

    if [[ -z "${target_host}" ]]; then
        err "Usage: ./scripts/build.sh deploy [-k|--ssh-key] [-i <keyfile>] [-u <user>] <host-or-ip>"
        exit 1
    fi

    local dist_dir="${REPO_ROOT}/dist"
    if [[ ! -d "${dist_dir}" ]] || [[ -z "$(ls -A "${dist_dir}" 2>/dev/null)" ]]; then
        err "dist/ is empty. Run './scripts/build.sh all' first."
        exit 1
    fi

    local target_spec="${target_host}"
    if [[ "${target_host}" != *@* && -n "${ssh_user}" ]]; then
        target_spec="${ssh_user}@${target_host}"
    fi

    local ssh_opts=(-o ConnectTimeout=5)
    if [[ -n "${identity_file}" ]]; then
        ssh_opts+=(-i "${identity_file}" -o IdentitiesOnly=yes)
    fi

    # Test keypair / ssh-agent auth first without prompting for a password
    if ssh "${ssh_opts[@]}" -o BatchMode=yes "${target_spec}" true >/dev/null 2>&1; then
        ok "Authenticated to ${target_spec} via SSH key / ssh-agent (skipping password auth)."
        ssh_opts+=(-o BatchMode=yes)
    elif [[ "${key_only}" -eq 1 ]]; then
        err "SSH key / ssh-agent authentication to ${target_spec} failed (and --ssh-key / --no-password was set)."
        err "Check that your key is loaded in ssh-agent ('ssh-add -l') or pass '-i <keyfile>'."
        exit 1
    else
        info "SSH key auth unavailable; falling back to interactive password login for ${target_spec}."
        # Reuse one SSH control connection inside a private temp dir so password users aren't prompted multiple times
        local ctrl_dir
        ctrl_dir="$(mktemp -d "${TMPDIR:-/tmp}/mister-chd-deploy.XXXXXX")"
        chmod 700 "${ctrl_dir}"
        local ctrl_path="${ctrl_dir}/ctl.sock"
        ssh_opts+=(-o ControlMaster=auto -o "ControlPath=${ctrl_path}" -o ControlPersist=30)
        trap 'ssh -o ControlPath="'"${ctrl_path}"'" -O exit "'"${target_spec}"'" >/dev/null 2>&1 || true; rm -rf "'"${ctrl_dir}"'"' RETURN
    fi

    info "Deploying ${dist_dir}/ to ${target_spec}:/media/fat/Scripts/ ..."
    ssh "${ssh_opts[@]}" "${target_spec}" "mkdir -p /media/fat/Scripts/.chd_accel /media/fat/_Utility"

    if [[ -f "${dist_dir}/chd_converter.sh" ]]; then
        scp "${ssh_opts[@]}" "${dist_dir}/chd_converter.sh" "${target_spec}:/media/fat/Scripts/"
    fi
    if [[ -f "${dist_dir}/chd_ripper.sh" ]]; then
        scp "${ssh_opts[@]}" "${dist_dir}/chd_ripper.sh" "${target_spec}:/media/fat/Scripts/"
    fi
    if [[ -d "${dist_dir}/.chd_accel" ]]; then
        if ssh "${ssh_opts[@]}" "${target_spec}" "command -v rsync >/dev/null 2>&1"; then
            local rsync_ssh_cmd
            printf -v rsync_ssh_cmd '%q ' ssh "${ssh_opts[@]}"
            # Omit -z (MiSTer's rsync 3.1.3 rejects old-style -z against rsync 3.2+,
            # and .rbf bitstreams are already compressed) and skip POSIX perms for FAT/exFAT.
            rsync -rtv --no-perms --no-owner --no-group --progress -e "${rsync_ssh_cmd}" \
                "${dist_dir}/.chd_accel/" "${target_spec}:/media/fat/Scripts/.chd_accel/"
        else
            scp "${ssh_opts[@]}" -r "${dist_dir}/.chd_accel/"* "${target_spec}:/media/fat/Scripts/.chd_accel/"
        fi
    fi
    if [[ -f "${dist_dir}/.chd_accel/chd_accel.rbf" ]]; then
        scp "${ssh_opts[@]}" "${dist_dir}/.chd_accel/chd_accel.rbf" "${target_spec}:/media/fat/_Utility/chd_accel.rbf"
    fi

    # Restart/install the optional _Utility -> chd_accel watcher unless --no-watcher was passed
    if [[ "${install_watcher}" -eq 1 && -f "${dist_dir}/.chd_accel/chd_watcher.sh" ]]; then
        info "Installing/refreshing optional _Utility core watcher in /media/fat/linux/user-startup.sh..."
        ssh "${ssh_opts[@]}" "${target_spec}" \
            "chmod +x /media/fat/Scripts/chd_converter.sh /media/fat/Scripts/chd_ripper.sh /media/fat/Scripts/.chd_accel/chd_watcher.sh 2>/dev/null || true; /media/fat/Scripts/.chd_accel/chd_watcher.sh --stop >/dev/null 2>&1 || true; /media/fat/Scripts/.chd_accel/chd_watcher.sh --install"
    fi

    ok "Deployment complete! Launch via Scripts (chd_converter / chd_ripper), '_Utility -> chd_accel', or SSH."
}

main() {
    if [[ $# -lt 1 ]]; then
        usage
        exit 1
    fi

    local cmd="$1"
    shift

    case "${cmd}" in
        verify-installers)
            cmd_verify_installers 1
            ;;
        image)
            cmd_image
            ;;
        check)
            cmd_check
            ;;
        sim)
            require_submodules
            info "Running RTL simulations in container..."
            docker_exec make sim
            ;;
        arm)
            require_submodules
            info "Cross-compiling ARM Linux host software in container and staging dist/..."
            docker_exec make arm package
            ;;
        fpga)
            info "Compiling Cyclone V FPGA bitstream (.rbf) in container and staging dist/..."
            docker_exec make fpga package
            ;;
        package)
            info "Staging MiSTer deployment bundle into dist/..."
            make -C "${REPO_ROOT}" package
            ;;
        all)
            require_submodules
            info "Running full build (sim + arm + fpga + package) in container..."
            docker_exec make all
            ;;
        release)
            info "Building MiSTer SD-root release zip..."
            make -C "${REPO_ROOT}" release "$@"
            ;;
        clean)
            info "Cleaning build outputs..."
            docker_exec make clean
            ;;
        shell)
            info "Starting interactive shell in '${IMAGE_NAME}'..."
            docker_exec /bin/bash
            ;;
        run)
            if [[ $# -lt 1 ]]; then
                err "Usage: ./scripts/build.sh run <command...>"
                exit 1
            fi
            docker_exec "$@"
            ;;
        deploy)
            cmd_deploy "$@"
            ;;
        -h|--help|help)
            usage
            ;;
        *)
            err "Unknown command: ${cmd}"
            echo
            usage
            exit 1
            ;;
    esac
}

main "$@"
