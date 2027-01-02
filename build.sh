#!/usr/bin/env bash
# Chrysalis-NX — Full Standalone Build Script
# Builds all Switch binaries (libstratosphere, chainloader, QLaunch daemon,
# QLaunch menu + GLSL shaders, standalone NRO, Manager, and 36/39-bit loader NPDMs).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
TOOLCHAIN="${DEVKITPRO}/cmake/Switch.cmake"
JOBS="${JOBS:-$(nproc)}"
VERSION="${VERSION:-2.4.0}"

export DEVKITPRO
export PATH="${DEVKITPRO}/tools/bin:${DEVKITPRO}/devkitA64/bin:${PATH}"

if [ ! -f "${TOOLCHAIN}" ]; then
    echo "ERROR: devkitPro Switch toolchain not found at ${TOOLCHAIN}" >&2
    echo "Run inside ghcr.io/autorunhq/switch-dev:2026.10.05 or devkitpro/devkita64." >&2
    exit 1
fi

echo "=== [1/7] Checking libstratosphere ==="
STRATO_LIB="${ROOT}/third_party/Atmosphere-libs/libstratosphere/lib/nintendo_nx_arm64_armv8a/release/libstratosphere.a"
if [ ! -f "${STRATO_LIB}" ]; then
    if [ ! -d "${ROOT}/third_party/Atmosphere-libs/libstratosphere" ]; then
        echo "ERROR: third_party/Atmosphere-libs submodule is empty. Run: git submodule update --init --recursive" >&2
        exit 1
    fi
    echo "Building libstratosphere (first build only)..."
    if ! grep -q "pglGetHostContentMetaInfo" "${DEVKITPRO}/libnx/include/switch/services/pgl.h" 2>/dev/null; then
        if command -v dkp-pacman >/dev/null 2>&1 && [ "$(id -u)" = "0" ]; then
            echo "Updating libnx via dkp-pacman for Atmosphere-libs compatibility..."
            dkp-pacman -Sy --noconfirm libnx || echo "dkp-pacman failed (e.g. HTTP 403); falling back to switchbrew/libnx source..."
        fi
        if ! grep -q "pglGetHostContentMetaInfo" "${DEVKITPRO}/libnx/include/switch/services/pgl.h" 2>/dev/null; then
            echo "Building libnx v4.12.0 directly from https://github.com/switchbrew/libnx ..."
            rm -rf /tmp/libnx_build
            git clone --depth 1 --branch v4.12.0 https://github.com/switchbrew/libnx.git /tmp/libnx_build
            make -C /tmp/libnx_build/nx -j"${JOBS}"
            make -C /tmp/libnx_build/nx install
            rm -rf /tmp/libnx_build
        fi
    fi
    make -C "${ROOT}/third_party/Atmosphere-libs/libstratosphere" -j"${JOBS}" nx_release
else
    echo "Using existing ${STRATO_LIB}"
fi

echo "=== [2/7] Generating 36-bit & 39-bit Full-RAM hbloader NPDMs ==="
mkdir -p "${ROOT}/build/loaders/loader_app" "${ROOT}/build/loaders/loader_app_39bit"
cp "${ROOT}/loaders/loader_app/main" "${ROOT}/build/loaders/loader_app/main"
cp "${ROOT}/loaders/loader_app/main" "${ROOT}/build/loaders/loader_app_39bit/main"
npdmtool "${ROOT}/loaders/loader_app/hbl_app36.json"       "${ROOT}/build/loaders/loader_app/main.npdm"
npdmtool "${ROOT}/loaders/loader_app_39bit/hbl_app39.json" "${ROOT}/build/loaders/loader_app_39bit/main.npdm"

echo "=== [3/7] Building Chrysalis Chainloader ==="
cmake -S "${ROOT}/chainloader" -B "${ROOT}/build/chainloader" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" -DDEVKITPRO="${DEVKITPRO}"
cmake --build "${ROOT}/build/chainloader" -j"${JOBS}"

echo "=== [4/7] Building Chrysalis QLaunch Daemon (0100000000001000/exefs.nsp) ==="
cmake -S "${ROOT}/daemon" -B "${ROOT}/build/daemon" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" -DDEVKITPRO="${DEVKITPRO}"
cmake --build "${ROOT}/build/daemon" -j"${JOBS}"

echo "=== [5/7] Building Chrysalis Manager (ChrysalisManager.nro) ==="
cmake -S "${ROOT}/manager" -B "${ROOT}/build/manager" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" -DDEVKITPRO="${DEVKITPRO}"
cmake --build "${ROOT}/build/manager" -j"${JOBS}"

echo "=== [6/7] Preparing Switch SDL2 (audout backend, zero audren) ==="
SDL2_AUDOUT_DIR="${ROOT}/build/sdl2-audout"
bash "${ROOT}/scripts/prepare_sdl2_audout.sh" "${DEVKITPRO}" "${SDL2_AUDOUT_DIR}"

echo "=== [7/7] Building Chrysalis Menu (QLaunch ExeFS + Standalone NRO + Shaders) ==="
cmake -S "${ROOT}/app" -B "${ROOT}/build/qlaunch" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" -DDEVKITPRO="${DEVKITPRO}" \
    -DSDL2_AUDOUT_DIR="${SDL2_AUDOUT_DIR}" -DCHRYSALIS_QLAUNCH=ON
cmake --build "${ROOT}/build/qlaunch" -j"${JOBS}"

cmake -S "${ROOT}/app" -B "${ROOT}/build/nro" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" -DDEVKITPRO="${DEVKITPRO}" \
    -DSDL2_AUDOUT_DIR="${SDL2_AUDOUT_DIR}" -DCHRYSALIS_QLAUNCH=OFF
cmake --build "${ROOT}/build/nro" -j"${JOBS}"

echo "=== Verifying zero audren symbols in linked ELFs ==="
for elf in "${ROOT}/build/qlaunch/ChrysalisNX.elf" "${ROOT}/build/nro/ChrysalisNX.elf"; do
    if [ -f "${elf}" ]; then
        has_audout="$(aarch64-none-elf-nm "${elf}" 2>/dev/null | grep -c "audoutInitialize" || true)"
        has_audren="$(aarch64-none-elf-nm "${elf}" 2>/dev/null | grep -c "audrenInitialize" || true)"
        if [ "${has_audout}" -lt 1 ]; then
            echo "FATAL: ${elf} is missing audoutInitialize!" >&2
            exit 1
        fi
        if [ "${has_audren}" -gt 0 ]; then
            echo "FATAL: ${elf} still links audrenInitialize!" >&2
            exit 1
        fi
        echo "OK: $(basename "$(dirname "${elf}")")/$(basename "${elf}") uses audout (zero audren)"
    fi
done

echo ""
echo "=== Build Complete ==="
ls -lh \
    "${ROOT}/build/daemon/exefs.nsp" \
    "${ROOT}/build/qlaunch/menu/main" \
    "${ROOT}/build/qlaunch/menu/main.npdm" \
    "${ROOT}/build/nro/ChrysalisNX.nro" \
    "${ROOT}/build/manager/ChrysalisManager.nro" \
    "${ROOT}/build/chainloader/chainloader.nro" \
    "${ROOT}/build/loaders/loader_app_39bit/main.npdm"
