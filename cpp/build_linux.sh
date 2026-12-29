#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
DEPS_DIR="${SCRIPT_DIR}/deps"
BUILD_DIR="${SCRIPT_DIR}/build/linux-release"

if command -v cmake >/dev/null 2>&1; then
    CMAKE_BIN="$(command -v cmake)"
elif [[ -x "${DEPS_DIR}/tools/cmake-3.31.6-linux-x86_64/bin/cmake" ]]; then
    CMAKE_BIN="${DEPS_DIR}/tools/cmake-3.31.6-linux-x86_64/bin/cmake"
else
    echo "[ERROR] cmake not found in PATH or ${DEPS_DIR}/tools/" >&2
    exit 1
fi

if [[ -z "${JAVA_HOME:-}" ]]; then
    if [[ -d "/usr/lib/jvm/default" && -f "/usr/lib/jvm/default/include/jni.h" ]]; then
        export JAVA_HOME="/usr/lib/jvm/default"
    fi
fi

"${CMAKE_BIN}" -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    ${JAVA_HOME:+-DJAVA_HOME="${JAVA_HOME}"}

"${CMAKE_BIN}" --build "${BUILD_DIR}" --target rtx_backend -j "$(nproc)"

mkdir -p "${ROOT_DIR}/src/main/resources/natives/linux"
cp -f "${BUILD_DIR}/librtx_backend.so" "${ROOT_DIR}/src/main/resources/natives/linux/librtx_backend.so"

if [[ -d "${DEPS_DIR}/DLSS/lib/Linux_x86_64/rel" ]]; then
    cp -f "${DEPS_DIR}/DLSS/lib/Linux_x86_64/rel"/libnvidia-ngx-dlss.so.* \
          "${ROOT_DIR}/src/main/resources/natives/linux/" 2>/dev/null || true
    cp -f "${DEPS_DIR}/DLSS/lib/Linux_x86_64/rel"/libnvidia-ngx-dlssd.so.* \
          "${ROOT_DIR}/src/main/resources/natives/linux/" 2>/dev/null || true
fi

echo "[OK] Built and staged Linux natives under ${ROOT_DIR}/src/main/resources/natives/linux/"
ls -lh "${ROOT_DIR}/src/main/resources/natives/linux/"
