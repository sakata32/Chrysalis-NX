#!/usr/bin/env bash
# Packages a drop-in microSD release ZIP for Chrysalis-NX.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="${1:-2.4.0}"
OUT_DIR="${ROOT}/dist"
STAGE="${OUT_DIR}/sd_stage"
ZIP_PATH="${OUT_DIR}/Chrysalis-NX-v${VERSION}.zip"

rm -rf "${STAGE}" "${ZIP_PATH}"
mkdir -p \
    "${STAGE}/atmosphere/contents/0100000000001000" \
    "${STAGE}/switch/ChrysalisNX/assets/shaders" \
    "${STAGE}/switch/ChrysalisNX/bin/menu" \
    "${STAGE}/switch/ChrysalisNX/bin/loader" \
    "${STAGE}/switch/ChrysalisNX/bin/loader_app" \
    "${STAGE}/switch/ChrysalisNX/bin/loader_app_39bit" \
    "${STAGE}/switch/ChrysalisNX/backups" \
    "${STAGE}/switch/ChrysalisNX/music" \
    "${STAGE}/switch/ChrysalisNX/sounds" \
    "${STAGE}/switch/ChrysalisNX/themes" \
    "${STAGE}/switch/ChrysalisManager"

# Active QLaunch daemon + backup copy for Chrysalis Manager
cp "${ROOT}/build/daemon/exefs.nsp" "${STAGE}/atmosphere/contents/0100000000001000/exefs.nsp"
cp "${ROOT}/build/daemon/exefs.nsp" "${STAGE}/switch/ChrysalisNX/backups/chrysalis_exefs.nsp"

# QLaunch menu + chainloader + loaders (uLoader, 36-bit Full-RAM, 39-bit Full-RAM for Chromium NX)
cp "${ROOT}/build/qlaunch/menu/main"       "${STAGE}/switch/ChrysalisNX/bin/menu/main"
cp "${ROOT}/build/qlaunch/menu/main.npdm"  "${STAGE}/switch/ChrysalisNX/bin/menu/main.npdm"
cp "${ROOT}/build/chainloader/chainloader.nro" "${STAGE}/switch/ChrysalisNX/bin/chainloader.nro"
cp "${ROOT}/loaders/loader/main"           "${STAGE}/switch/ChrysalisNX/bin/loader/main"
cp "${ROOT}/loaders/loader/main.npdm"      "${STAGE}/switch/ChrysalisNX/bin/loader/main.npdm"
cp "${ROOT}/build/loaders/loader_app/main"      "${STAGE}/switch/ChrysalisNX/bin/loader_app/main"
cp "${ROOT}/build/loaders/loader_app/main.npdm" "${STAGE}/switch/ChrysalisNX/bin/loader_app/main.npdm"
cp "${ROOT}/build/loaders/loader_app_39bit/main"      "${STAGE}/switch/ChrysalisNX/bin/loader_app_39bit/main"
cp "${ROOT}/build/loaders/loader_app_39bit/main.npdm" "${STAGE}/switch/ChrysalisNX/bin/loader_app_39bit/main.npdm"

# Standalone NRO + Emergency/Home Switcher Manager
cp "${ROOT}/build/nro/ChrysalisNX.nro"           "${STAGE}/switch/ChrysalisNX/ChrysalisNX.nro"
cp "${ROOT}/build/manager/ChrysalisManager.nro"  "${STAGE}/switch/ChrysalisManager/ChrysalisManager.nro"

# Clean-room QLaunch assets (certs, fonts, icons, clean synthesized sounds, source-compiled shaders)
cp -r "${ROOT}/app/romfs/certs"  "${STAGE}/switch/ChrysalisNX/assets/"
cp -r "${ROOT}/app/romfs/fonts"  "${STAGE}/switch/ChrysalisNX/assets/"
cp -r "${ROOT}/app/romfs/icons"  "${STAGE}/switch/ChrysalisNX/assets/"
cp -r "${ROOT}/app/romfs/sounds" "${STAGE}/switch/ChrysalisNX/assets/"
cp "${ROOT}/build/qlaunch/compiled_shaders/"*.dksh "${STAGE}/switch/ChrysalisNX/assets/shaders/"

# Include license & notices in release archive
cp "${ROOT}/LICENSE"                "${STAGE}/switch/ChrysalisNX/LICENSE"
cp "${ROOT}/THIRD_PARTY_NOTICES.md" "${STAGE}/switch/ChrysalisNX/THIRD_PARTY_NOTICES.md"

(cd "${STAGE}" && python3 -c '
import os, sys, zipfile
out = sys.argv[1]
with zipfile.ZipFile(out, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    for root, dirs, files in os.walk("."):
        dirs.sort()
        files.sort()
        if not dirs and not files and root != ".":
            arc = os.path.relpath(root, ".") + "/"
            zf.writestr(arc, b"")
        for f in files:
            p = os.path.join(root, f)
            arc = os.path.relpath(p, ".")
            zf.write(p, arc)
print(f"Created {out} ({os.path.getsize(out)/1048576:.2f} MiB)")
' "${ZIP_PATH}")

rm -rf "${STAGE}"
