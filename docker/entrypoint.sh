#!/usr/bin/env bash
# Runs INSIDE the container only. Dispatches build/test/smoke/deb work.
# This script must never touch host devices or sockets; it asserts their
# absence first (fail closed if isolation was misconfigured).
set -euo pipefail

SRC="${UMR_SRC:-/src}"
cd "${SRC}"

usage() {
    cat <<'EOF'
Usage (inside container): entrypoint.sh <command> [args]

  test [debug|release]   Configure + build + ctest (default: release)
  test-all               test debug, then test release
  build [debug|release]  Configure + build only (default: release)
  smoke [debug|release]  --help/--version/validate/ldd checks (no daemon)
  deb                    Build .deb in-container; copy to /out if mounted
  verify                 test release + smoke + deb (no host export)
  shell                  Interactive bash (debugging the image only)
EOF
}

assert_isolation() {
    # Fail closed: if any of these exist, the container was started with
    # host devices/sockets mounted and must not proceed.
    local fail=0
    if [[ -e /dev/uinput ]]; then echo "ISOLATION VIOLATION: /dev/uinput present" >&2; fail=1; fi
    if [[ -S /run/ubuntu-mouse-remap/daemon.sock ]]; then echo "ISOLATION VIOLATION: host daemon socket present" >&2; fail=1; fi
    if compgen -G "/dev/input/event*" >/dev/null; then echo "ISOLATION VIOLATION: host input devices present" >&2; fail=1; fi
    if [[ "${fail}" -ne 0 ]]; then exit 3; fi
    echo "==> isolation check OK: no /dev/uinput, no /dev/input/event*, no host daemon socket"
}

if [[ ! -w /src/build ]]; then
    echo "ERROR: /src/build is not writable by uid=$(id -u)." >&2
    echo "       The build volume was likely created with wrong ownership." >&2
    echo "       Fix: docker volume rm ubuntu-mouse-remap-build   # then re-run" >&2
    exit 3
fi

preset="${2:-release}"
[[ "${preset}" == "debug" || "${preset}" == "release" ]] || { echo "Unknown preset: ${preset}" >&2; exit 2; }

do_test() {
    local p="$1"
    echo "==> Configuring (${p})"
    cmake --preset "${p}"
    echo "==> Building (${p})"
    cmake --build --preset "${p}" --parallel
    echo "==> Testing (${p})"
    ctest --preset "${p}" --output-on-failure
}

do_build() {
    cmake --preset "$1"
    cmake --build --preset "$1" --parallel
}

do_smoke() {
    local p="$1"
    local bin="build/${p}"
    [[ -x "${bin}/mouse-remapd" && -x "${bin}/mouse-remap" ]] || do_build "${p}"
    echo "==> ${bin}/mouse-remapd --help"
    "${bin}/mouse-remapd" --help
    echo "==> ${bin}/mouse-remap --help / --version"
    "${bin}/mouse-remap" --help
    "${bin}/mouse-remap" --version
    echo "==> validate example config (pure file parse; no socket involved)"
    "${bin}/mouse-remap" validate "${SRC}/config/example.yaml"
    echo "==> ldd: no unresolved libraries"
    ! ldd "${bin}/mouse-remapd" "${bin}/mouse-remap" | grep -q "not found"
    # Negative check: there is no daemon to talk to in here. A successful
    # `status` would mean the host socket leaked into the container.
    echo "==> status must fail (no host daemon reachable from inside)"
    if "${bin}/mouse-remap" --socket /run/ubuntu-mouse-remap/daemon.sock status; then
        echo "ISOLATION VIOLATION: reached a daemon at the host socket path" >&2
        exit 3
    fi
    echo "==> smoke OK"
}

do_deb() {
    # Reuse the project's own packaging script; everything (configure,
    # build, ctest, cpack, dpkg-deb checks) runs in-container. Its
    # build dir is /src/build/deb, i.e. the named volume under compose.
    local out="${1:-/src/build/deb-out}"
    mkdir -p "${out}"
    "${SRC}/scripts/build-deb.sh" --output-dir "${out}" --clean
    if [[ -d /out && -w /out ]]; then
        echo "==> Exporting .deb to mounted /out"
        cp -v "${out}"/ubuntu-mouse-remap_*.deb /out/
    else
        echo "==> .deb kept in-container at ${out} (mount /out to export)"
    fi
}

assert_isolation

case "${1:-test}" in
    test)       do_test "${preset}" ;;
    test-all)   do_test debug; do_test release ;;
    build)      do_build "${preset}" ;;
    smoke)      do_smoke "${preset}" ;;
    deb)        do_deb ;;
    verify)     do_test release; do_smoke release; do_deb ;;
    shell)      exec bash ;;
    -h|--help|help) usage ;;
    *)          echo "Unknown command: $1" >&2; usage >&2; exit 2 ;;
esac
