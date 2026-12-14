#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PLUGIN_SRC="${SCRIPT_DIR}/obs-ram-react"

if [[ ! -f "${PLUGIN_SRC}/bin/64bit/obs-ram-react.so" ]]; then
    echo "Error: Could not find ${PLUGIN_SRC}/bin/64bit/obs-ram-react.so"
    exit 1
fi

TARGETS=()

# Native OBS user plugin directory
NATIVE_DIR="${HOME}/.config/obs-studio/plugins/obs-ram-react"
TARGETS+=("${NATIVE_DIR}")

# Flatpak OBS plugin directory (if Flatpak OBS is installed)
FLATPAK_BASE="${HOME}/.var/app/com.obsproject.Studio/config/obs-studio"
if [[ -d "${FLATPAK_BASE}" ]] || command -v flatpak >/dev/null 2>&1 && flatpak info com.obsproject.Studio >/dev/null 2>&1; then
    TARGETS+=("${FLATPAK_BASE}/plugins/obs-ram-react")
fi

for DST in "${TARGETS[@]}"; do
    echo "Installing React Video Loader to: ${DST}"
    mkdir -p "${DST}/bin/64bit" "${DST}/data/locale" "${DST}/data/tools"
    cp -f "${PLUGIN_SRC}/bin/64bit/obs-ram-react.so" "${DST}/bin/64bit/obs-ram-react.so"
    cp -f "${PLUGIN_SRC}/data/locale/en-US.ini" "${DST}/data/locale/en-US.ini"
    if [[ -f "${PLUGIN_SRC}/data/tools/yt-dlp" ]]; then
        cp -f "${PLUGIN_SRC}/data/tools/yt-dlp" "${DST}/data/tools/yt-dlp"
        chmod +x "${DST}/data/tools/yt-dlp"
    fi
    if [[ -f "${PLUGIN_SRC}/data/tools/deno" ]]; then
        cp -f "${PLUGIN_SRC}/data/tools/deno" "${DST}/data/tools/deno"
        chmod +x "${DST}/data/tools/deno"
    fi
done

echo ""
echo "Installed React Video Loader successfully!"
echo "Restart OBS Studio, then open Docks -> React Video Loader (or add a 'React Video Loader' source)."
