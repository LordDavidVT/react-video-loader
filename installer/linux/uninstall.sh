#!/usr/bin/env bash
set -euo pipefail

REMOVED=0
for DIR in \
    "${HOME}/.config/obs-studio/plugins/obs-ram-react" \
    "${HOME}/.var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-ram-react"; do
    if [[ -d "${DIR}" ]]; then
        echo "Removing ${DIR}"
        rm -rf "${DIR}"
        REMOVED=1
    fi
done

if [[ "${REMOVED}" -eq 1 ]]; then
    echo "React Video Loader uninstalled. Restart OBS Studio."
else
    echo "React Video Loader was not found in user OBS plugin directories."
fi
