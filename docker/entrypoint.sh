#!/usr/bin/env bash
# Runs INSIDE the container only. Dispatches build/test/smoke/deb work.
# This script must never touch host devices or sockets; it asserts their
# absence first (fail closed if isolation was misconfigured).
set -euo pipefail

SRC="${INPUT_REMAPPER_SRC:-/src}"
BUILD_ROOT="${INPUT_REMAPPER_BUILD_DIR:-/build}"
BUILD_ROOT="${BUILD_ROOT%/}"
export INPUT_REMAPPER_BUILD_DIR="${BUILD_ROOT}"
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
    if [[ -S /run/input-remapper/daemon.sock ]]; then echo "ISOLATION VIOLATION: host daemon socket present" >&2; fail=1; fi
    if [[ -S /run/ubuntu-mouse-remap/daemon.sock ]]; then echo "ISOLATION VIOLATION: pre-rename host daemon socket present" >&2; fail=1; fi
    if compgen -G "/dev/input/event*" >/dev/null; then echo "ISOLATION VIOLATION: host input devices present" >&2; fail=1; fi
    if [[ "${fail}" -ne 0 ]]; then exit 3; fi
    echo "==> isolation check OK: no /dev/uinput, no /dev/input/event*, no host daemon socket"
}

if [[ ! -w "${BUILD_ROOT}" ]]; then
    echo "ERROR: ${BUILD_ROOT} is not writable by uid=$(id -u)." >&2
    echo "       The build volume was likely created with wrong ownership." >&2
    echo "       Fix: docker compose down -v   # then re-run (recreates the build volume)" >&2
    exit 3
fi

preset="${2:-release}"
# `deb` forwards its own arguments (e.g. --revision 2) to build-deb.sh (B5);
# other commands take a build preset as $2.
if [[ "${1:-test}" != "deb" ]]; then
    [[ "${preset}" == "debug" || "${preset}" == "release" ]] || { echo "Unknown preset: ${preset}" >&2; exit 2; }
fi

clean_if_relocated() {
    local dir="$1"
    local cache="${dir}/CMakeCache.txt"
    if [[ -f "${cache}" ]]; then
        local cached_dir
        cached_dir="$(grep -m1 '^CMAKE_CACHEFILE_DIR:INTERNAL=' "${cache}" | cut -d= -f2- || true)"
        if [[ -n "${cached_dir}" && "${cached_dir}" != "${dir}" ]]; then
            echo "==> Cleaning relocated build dir ${dir} (cached for ${cached_dir})"
            rm -rf "${dir}"
        fi
    fi
}

do_build() {
    local p="$1"
    local dir="${BUILD_ROOT}/${p}"
    clean_if_relocated "${dir}"
    echo "==> Configuring (${p})"
    cmake --preset "${p}" -B "${dir}"
    echo "==> Building (${p})"
    cmake --build "${dir}" --parallel
}

do_test() {
    local p="$1"
    local dir="${BUILD_ROOT}/${p}"
    do_build "${p}"
    echo "==> Testing (${p})"
    ctest --test-dir "${dir}" --output-on-failure
}

do_smoke() {
    local p="$1"
    local bin="${BUILD_ROOT}/${p}"
    # Always rebuild: smoke must never test stale binaries from the volume (B3).
    do_build "${p}"
    echo "==> ${bin}/input-remapperd --help"
    "${bin}/input-remapperd" --help
    echo "==> ${bin}/input-remapper --help / --version"
    "${bin}/input-remapper" --help
    "${bin}/input-remapper" --version
    echo "==> validate example config (pure file parse; no socket involved)"
    "${bin}/input-remapper" validate "${SRC}/config/example.yaml"
    echo "==> ldd: no unresolved libraries"
    # `if cmd | grep; then exit` form: `! cmd | grep` under set -e/pipefail
    # can never fail the script (B1).
    ldd_output="$(ldd "${bin}/input-remapperd" "${bin}/input-remapper")"
    echo "${ldd_output}"
    if grep -q "not found" <<<"${ldd_output}"; then
        echo "SMOKE FAILURE: unresolved shared libraries" >&2
        exit 1
    fi
    # Negative check: there is no daemon to talk to in here. A successful
    # `status` would mean the host socket leaked into the container.
    echo "==> status must fail (no host daemon reachable from inside)"
    if "${bin}/input-remapper" status --socket /run/input-remapper/daemon.sock; then
        echo "ISOLATION VIOLATION: reached a daemon at the host socket path" >&2
        exit 3
    fi
    # PTY smoke (review follow-up): launch the real TUI under a pty at a
    # small 40x12 size (also exercising the responsive layout, L16), then
    # quit with 'q'. Fails if the TUI never renders or hangs.
    if command -v script >/dev/null 2>&1; then
        echo "==> PTY smoke: TUI under script(1) at 40x12, quit with q"
        printf 'q' | timeout 20 script -qec \
            "stty cols 40 rows 12; exec ${bin}/input-remapper --ignore-wayland-check --config /tmp/input-remapper-smoke.yaml" \
            /dev/null > /tmp/input-remapper-pty.out 2>&1 || true
        if ! grep -q "Devices" /tmp/input-remapper-pty.out; then
            echo "PTY SMOKE FAILURE: TUI did not render under pty" >&2
            cat /tmp/input-remapper-pty.out >&2
            exit 1
        fi
        echo "==> PTY smoke OK"
    else
        echo "==> PTY smoke skipped (script(1) unavailable)"
    fi
    echo "==> smoke OK"
}

do_deb() {
    # Reuse the project's own packaging script; everything (configure,
    # build, ctest, cpack, dpkg-deb checks) runs in-container. Its
    # build dir is ${BUILD_ROOT}/deb, i.e. the named volume under compose.
    # Extra args (e.g. --revision 2) are forwarded to build-deb.sh (B5).
    local out="${BUILD_ROOT}/deb-out"
    mkdir -p "${out}"
    "${SRC}/scripts/build-deb.sh" --output-dir "${out}" --clean "$@"

    local deb_files=("${out}"/input-remapper-cpp_*.deb)
    local deb_file="${deb_files[0]}"
    if [[ ${#deb_files[@]} -ne 1 || ! -f "${deb_file}" ]]; then
        echo "DEB CHECK FAILURE: expected 1 .deb in ${out}, found ${#deb_files[@]}" >&2
        exit 1
    fi

    local ctrl_dir
    ctrl_dir="$(mktemp -d /tmp/input-remapper-deb-ctrl.XXXXXX)"
    _DEB_CTRL_DIR="${ctrl_dir}"
    trap 'rm -rf -- "${_DEB_CTRL_DIR:-}"' EXIT
    dpkg-deb --control "${deb_file}" "${ctrl_dir}"

    if ! grep -qx 'Package: input-remapper-cpp' "${ctrl_dir}/control"; then
        echo "DEB CHECK FAILURE: expected 'Package: input-remapper-cpp' in control file" >&2
        cat "${ctrl_dir}/control" >&2
        exit 1
    fi
    if ! grep -qE '^Conflicts:([[:space:]]+|.*, *)input-remapper($|[[:space:],(])' "${ctrl_dir}/control"; then
        echo "DEB CHECK FAILURE: expected 'Conflicts: input-remapper' in control file" >&2
        cat "${ctrl_dir}/control" >&2
        exit 1
    fi

    local script
    for script in postinst prerm postrm; do
        if [[ ! -f "${ctrl_dir}/${script}" ]]; then
            echo "DEB CHECK FAILURE: missing maintainer script ${script}" >&2
            exit 1
        fi
        sh -n "${ctrl_dir}/${script}"
    done
    if ! grep -qE 'udevadm trigger --settle.*uinput' "${ctrl_dir}/postinst"; then
        echo "DEB CHECK FAILURE: postinst does not run 'udevadm trigger --settle' for uinput" >&2
        exit 1
    fi

    local deb_contents
    deb_contents="$(dpkg-deb --contents "${deb_file}")"
    local req_file
    for req_file in \
        ./usr/lib/udev/rules.d/99-input-remapper.rules \
        ./usr/lib/modules-load.d/input-remapper.conf \
        ./usr/lib/systemd/system/input-remapperd.service; do
        if ! grep -qF "${req_file}" <<<"${deb_contents}"; then
            echo "DEB CHECK FAILURE: missing packaged file ${req_file}" >&2
            exit 1
        fi
    done
    rm -rf -- "${ctrl_dir}"
    _DEB_CTRL_DIR=""
    echo "==> .deb maintainer scripts and payload checks OK"

    if [[ -d /out && -w /out ]]; then
        echo "==> Exporting .deb to mounted /out"
        # build-deb.sh cleans the output dir, so exactly one .deb exists.
        cp -v "${deb_file}" /out/
    else
        echo "==> .deb kept in-container at ${out} (mount /out to export)"
    fi
    # The packaged unit must point at a binary the package ships (B6/L4).
    local unit_file
    unit_file="$(dpkg-deb --fsys-tarfile "${deb_file}" | tar -xOf - ./usr/lib/systemd/system/input-remapperd.service)"
    if ! grep -qE '^ExecStart=/usr/bin/input-remapperd([[:space:]]|$)' <<<"${unit_file}"; then
        echo "DEB CHECK FAILURE: packaged unit ExecStart does not point to /usr/bin/input-remapperd" >&2
        echo "${unit_file}" >&2
        exit 1
    fi
    echo "==> Packaged unit ExecStart: $(grep '^ExecStart=' <<<"${unit_file}")"
}

assert_isolation

case "${1:-test}" in
    test)       do_test "${preset}" ;;
    test-all)   do_test debug; do_test release ;;
    build)      do_build "${preset}" ;;
    smoke)      do_smoke "${preset}" ;;
    deb)        shift; do_deb "$@" ;;
    verify)     do_test release; do_smoke release; do_deb ;;
    shell)      exec bash ;;
    -h|--help|help) usage ;;
    *)          echo "Unknown command: $1" >&2; usage >&2; exit 2 ;;
esac
