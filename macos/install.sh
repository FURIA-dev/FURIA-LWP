#!/usr/bin/env bash
# Install this build for the current user. Existing app/saver bundles are preserved.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
APP_DEST=${FURIA_APP_DEST:-"$HOME/Applications/FURIA-LWP.app"}
SAVER_DEST=${FURIA_SAVER_DEST:-"$HOME/Library/Screen Savers/FURIA-LWP.saver"}
MODELS=${FURY_MODELS_DIR:-"$HOME/Library/Application Support/FURIA-LWP/models"}
[[ ${1:-} == "" || ${1:-} == --no-models ]] || { echo "usage: bash macos/install.sh [--no-models]" >&2; exit 1; }
for item in FURIA-LWP.app FURIA-LWP.saver; do
    [[ -d "$ROOT/build/macos/$item" ]] || { echo "Build first: bash macos/build-macos.sh" >&2; exit 1; }
done
for target in "$APP_DEST" "$SAVER_DEST"; do
    [[ ! -e "$target" ]] || { echo "Preserved existing bundle: $target. Move it aside before installing an update." >&2; exit 1; }
done
if [[ ${1:-} != --no-models ]]; then
    if command -v python3 >/dev/null; then
        python3 "$ROOT/tools/fetch_models.py" "$MODELS" || echo "Continuing with examples; manual setup: docs/SETUP.md" >&2
    else
        echo "Python 3 is needed for automatic model setup. Continuing with examples; see docs/SETUP.md." >&2
    fi
fi
mkdir -p "$(dirname "$APP_DEST")" "$(dirname "$SAVER_DEST")"
ditto "$ROOT/build/macos/FURIA-LWP.app" "$APP_DEST"
ditto "$ROOT/build/macos/FURIA-LWP.saver" "$SAVER_DEST"
echo "Installed wallpaper: $APP_DEST"
echo "Installed screensaver: $SAVER_DEST (select FURIA-LWP in System Settings > Screen Saver)"
