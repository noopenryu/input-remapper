#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

OUTPUT_DIR="${REPO_ROOT}/dist"
REVISION="1"
SKIP_TESTS=false
CLEAN=false

usage() {
    cat <<'EOF'
Usage: build-deb.sh [options]

Build a Debian (.deb) package for ubuntu-mouse-remap.

Options:
  --output-dir <dir>   Output directory for the .deb package (default: dist)
  --revision <rev>     Debian package revision suffix (default: 1)
  --skip-tests         Skip running ctest before packaging
  --clean              Remove build/deb before configuring
  -h, --help           Show this help message and exit
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --output-dir)
            if [[ $# -lt 2 ]]; then
                echo "Error: --output-dir requires an argument" >&2
                exit 1
            fi
            OUTPUT_DIR="$2"
            shift 2
            ;;
        --revision)
            if [[ $# -lt 2 ]]; then
                echo "Error: --revision requires an argument" >&2
                exit 1
            fi
            REVISION="$2"
            shift 2
            ;;
        --skip-tests)
            SKIP_TESTS=true
            shift
            ;;
        --clean)
            CLEAN=true
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Error: Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

for tool in cmake ninja cpack dpkg-deb dpkg-shlibdeps; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "Error: Required tool '${tool}' not found in PATH." >&2
        exit 1
    fi
done

mkdir -p "${OUTPUT_DIR}"
OUTPUT_DIR="$(cd "${OUTPUT_DIR}" && pwd)"

BUILD_DIR="${REPO_ROOT}/build/deb"
if [[ "${CLEAN}" == true ]]; then
    rm -rf "${BUILD_DIR}"
fi

echo "==> Configuring CMake (Release, /usr, revision=${REVISION})"
cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DUMR_DEB_REVISION="${REVISION}"

echo "==> Building project"
cmake --build "${BUILD_DIR}" --parallel

if [[ "${SKIP_TESTS}" == false ]]; then
    echo "==> Running tests"
    ctest --test-dir "${BUILD_DIR}" --output-on-failure
fi

echo "==> Creating .deb package in ${OUTPUT_DIR}"
cpack --config "${BUILD_DIR}/CPackConfig.cmake" -G DEB -B "${OUTPUT_DIR}"

DEB_FILE="$(ls -t "${OUTPUT_DIR}"/ubuntu-mouse-remap_*.deb 2>/dev/null | head -n 1 || true)"
if [[ -z "${DEB_FILE}" ]]; then
    echo "Error: No .deb package found in ${OUTPUT_DIR}" >&2
    exit 1
fi

echo ""
echo "==> Built package: ${DEB_FILE}"
echo ""
dpkg-deb --info "${DEB_FILE}"
echo ""
dpkg-deb --contents "${DEB_FILE}"
