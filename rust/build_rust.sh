#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

if ! command -v cargo >/dev/null 2>&1; then
    echo "[ERROR] cargo not found in PATH" >&2
    exit 1
fi

cd "${SCRIPT_DIR}/orion-farfield"
cargo build --release

mkdir -p dist "${ROOT_DIR}/src/main/resources/natives/linux"
cp -f target/release/liborion_farfield.so dist/liborion_farfield.so
cp -f dist/liborion_farfield.so "${ROOT_DIR}/src/main/resources/natives/linux/liborion_farfield.so"

echo "[OK] Built and staged liborion_farfield.so under ${ROOT_DIR}/src/main/resources/natives/linux/"
