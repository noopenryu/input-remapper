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

Build a Debian (.deb) package for input-remapper (package name: input-remapper-cpp).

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

# Docker-only rule (AGENTS.md): refuse to run on the host, where the real
# input-remapperd service runs. The container sets INPUT_REMAPPER_IN_CONTAINER=1 (see
# compose.yaml environment); direct in-container runs inherit it.
if [[ "${INPUT_REMAPPER_IN_CONTAINER:-}" != "1" ]]; then
    echo "Error: build-deb.sh must run inside Docker (see docs/development.md);" >&2
    echo "       use ./scripts/docker.sh deb instead of running it on the host." >&2
    exit 1
fi

for tool in cmake ninja cpack dpkg-deb dpkg-shlibdeps strip; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "Error: Required tool '${tool}' not found in PATH." >&2
        exit 1
    fi
done

mkdir -p "${OUTPUT_DIR}"
OUTPUT_DIR="$(cd "${OUTPUT_DIR}" && pwd)"

BUILD_ROOT="${INPUT_REMAPPER_BUILD_DIR:-${REPO_ROOT}/build}"
BUILD_DIR="${BUILD_ROOT%/}/deb"
if [[ "${CLEAN}" == true ]]; then
    rm -rf "${BUILD_DIR}"
elif [[ -f "${BUILD_DIR}/CMakeCache.txt" ]]; then
    cached_dir="$(grep -m1 '^CMAKE_CACHEFILE_DIR:INTERNAL=' "${BUILD_DIR}/CMakeCache.txt" | cut -d= -f2- || true)"
    if [[ -n "${cached_dir}" && "${cached_dir}" != "${BUILD_DIR}" ]]; then
        echo "==> Cleaning relocated build dir ${BUILD_DIR} (cached for ${cached_dir})"
        rm -rf "${BUILD_DIR}"
    fi
fi

echo "==> Configuring CMake (Release, /usr, revision=${REVISION})"
cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_INSTALL_FULL_BINDIR=/usr/bin \
    -DINPUT_REMAPPER_UNIT_BINDIR=/usr/bin \
    -DINPUT_REMAPPER_DEB_REVISION="${REVISION}"

echo "==> Building project"
cmake --build "${BUILD_DIR}" --parallel

if [[ "${SKIP_TESTS}" == false ]]; then
    echo "==> Running tests"
    ctest --test-dir "${BUILD_DIR}" --output-on-failure
fi

# Reproducible timestamps when git metadata is available (B10).
if [[ -z "${SOURCE_DATE_EPOCH:-}" ]] && command -v git >/dev/null 2>&1 && \
   git -C "${REPO_ROOT}" rev-parse --git-dir >/dev/null 2>&1; then
    SOURCE_DATE_EPOCH="$(git -C "${REPO_ROOT}" log -1 --format=%ct 2>/dev/null || true)"
    export SOURCE_DATE_EPOCH
fi

echo "==> Creating .deb package in ${OUTPUT_DIR}"
# Clean stale artifacts so the directory holds exactly the new package and
# selection below is deterministic (not newest-mtime guessing) (B4).
rm -f "${OUTPUT_DIR}"/input-remapper-cpp_*.deb
cpack --config "${BUILD_DIR}/CPackConfig.cmake" -G DEB -B "${OUTPUT_DIR}"

# CPack names the file deterministically; select exactly that file (B4).
EXPECTED_NAME="$(grep -E '^set\(CPACK_PACKAGE_FILE_NAME ' "${BUILD_DIR}/CPackConfig.cmake" | head -n 1 | sed -E 's/.*"(.*)".*/\1/' || true)"
DEB_FILE=""
if [[ -n "${EXPECTED_NAME}" && -f "${OUTPUT_DIR}/${EXPECTED_NAME}.deb" ]]; then
    DEB_FILE="${OUTPUT_DIR}/${EXPECTED_NAME}.deb"
else
    DEB_FILE="$(ls -t "${OUTPUT_DIR}"/input-remapper-cpp_*.deb 2>/dev/null | head -n 1 || true)"
fi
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
