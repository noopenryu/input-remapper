#!/usr/bin/env bash
# Host-side thin launcher. This is the ONLY part that runs on the host,
# and all it does is invoke `docker compose run`. No cmake/ctest/apt/
# systemctl writes happen here: build, test, packaging and verification
# all happen inside the container (see docs/development.md).
#
# Around the run it takes a read-only snapshot of the host service
# state (MainPID, socket/config/device inodes+mtimes) and compares it
# afterwards, failing if the host daemon service was disturbed.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${REPO_ROOT}"

HOST_CHECK=true
usage() {
    cat <<'EOF'
Usage: scripts/docker.sh [--no-host-check] <command> [args]

  test [debug|release]   Build + run the Catch2 suite in Docker (default release)
  test-all               Build + test debug and release presets
  build [debug|release]  Build only (both binaries + tests) in Docker
  smoke [debug|release]  In-container CLI smoke checks (no daemon started)
  verify                 test + smoke + .deb build/verify, all in Docker
  deb                    Like verify's packaging step, exports .deb to dist/
  shell                  Bash inside the test container (debugging only)

Options:
  --no-host-check        Skip the before/after host-service snapshot check
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-host-check) HOST_CHECK=false; shift ;;
        -h|--help) usage; exit 0 ;;
        *) break ;;
    esac
done

COMMAND="${1:-test}"
[[ $# -ge 1 ]] && shift || true

case "${COMMAND}" in
    test|test-all|build|smoke|deb|verify|shell) ;;
    help) usage; exit 0 ;;
    *)
        echo "Error: Unknown command: ${COMMAND}" >&2
        usage >&2
        exit 2
        ;;
esac

command -v docker >/dev/null 2>&1 || { echo "Error: docker not found in PATH" >&2; exit 1; }
docker compose version >/dev/null 2>&1 || { echo "Error: 'docker compose' plugin not available" >&2; exit 1; }

export INPUT_REMAPPER_UID="${INPUT_REMAPPER_UID:-$(id -u)}"
export INPUT_REMAPPER_GID="${INPUT_REMAPPER_GID:-$(id -g)}"
# Running under sudo would map UID 0 into the container and poison the build
# volume with root-owned objects (B12); refuse instead mis-mapping silently.
if [[ "${INPUT_REMAPPER_UID}" == "0" ]]; then
    echo "Error: refusing to run with UID 0 (sudo); run as your normal user." >&2
    exit 1
fi

# --- read-only host snapshot (no service is started/stopped/touched) ---
snapshot() {
    # Watch both names: a host still running the pre-rename mouse-remapd
    # service must be protected until it is migrated to input-remapperd.
    if command -v systemctl >/dev/null 2>&1; then
        systemctl show input-remapperd -p MainPID -p ActiveState -p SubState -p NRestarts 2>/dev/null || echo "input-remapperd: absent"
        systemctl show mouse-remapd -p MainPID -p ActiveState -p SubState -p NRestarts 2>/dev/null || echo "mouse-remapd: absent"
    fi
    stat -c '%n inode=%i mtime=%y size=%s mode=%a' \
        /run/input-remapper/daemon.sock \
        /etc/input-remapper/config.yaml \
        /run/ubuntu-mouse-remap/daemon.sock \
        /etc/ubuntu-mouse-remap/config.yaml \
        /dev/uinput 2>/dev/null || true
}

BEFORE=""
if [[ "${HOST_CHECK}" == true ]]; then
    BEFORE="$(snapshot)"
    echo "==> Host snapshot (before)"
    echo "${BEFORE}"
fi

# deb is the one command allowed to write a host artifact (dist/*.deb,
# gitignored). It does so via an explicit extra bind mount to /out.
COMPOSE_EXTRA=()
if [[ "${COMMAND}" == "deb" ]]; then
    mkdir -p "${REPO_ROOT}/dist"
    # Forward extra args (e.g. --revision 2) into the container (B5).
    COMPOSE_EXTRA=(run --rm -v "${REPO_ROOT}/dist:/out" input-remapper deb "$@")
else
    COMPOSE_EXTRA=(run --rm input-remapper "${COMMAND}" "$@")
fi

echo "==> docker compose ${COMPOSE_EXTRA[*]}"
set +e
docker compose "${COMPOSE_EXTRA[@]}"
RC=$?
set -e

if [[ "${HOST_CHECK}" == true ]]; then
    AFTER="$(snapshot)"
    echo "==> Host snapshot (after)"
    echo "${AFTER}"
    if [[ "${BEFORE}" != "${AFTER}" ]]; then
        echo "ERROR: host daemon service state changed during the Docker run!" >&2
        echo "       (If you restarted it yourself concurrently, re-run.)" >&2
        exit 3
    fi
    echo "==> Host snapshot unchanged: running service not impacted"
fi

exit "${RC}"
