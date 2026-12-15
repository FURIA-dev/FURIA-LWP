#!/usr/bin/env bash
# Install this build for the current user. Existing app/saver bundles are preserved.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
APP_DEST=${FURIA_APP_DEST:-"$HOME/Applications/FURIA-LWP.app"}
SAVER_DEST=${FURIA_SAVER_DEST:-"$HOME/Library/Screen Savers/FURIA-LWP.saver"}
MODELS=${FURY_MODELS_DIR:-"$HOME/Library/Application Support/FURIA-LWP/models"}
SETTINGS=${FURY_SETTINGS_INI:-"$HOME/Library/Application Support/FURIA-LWP/settings.ini"}
SAVER_SUPPORT=${FURIA_SAVER_SUPPORT:-"$HOME/Library/Containers/com.apple.ScreenSaver.Engine.legacyScreenSaver/Data/Library/Application Support/FURIA-LWP"}
[[ $# == 0 ]] || { echo "usage: bash macos/install.sh" >&2; exit 1; }
for item in FURIA-LWP.app FURIA-LWP.saver; do
    [[ -d "$ROOT/build/macos/$item" ]] || { echo "Build first: bash macos/build-macos.sh" >&2; exit 1; }
done
for target in "$APP_DEST" "$SAVER_DEST"; do
    [[ ! -e "$target" ]] || { echo "Preserved existing bundle: $target. Move it aside before installing an update." >&2; exit 1; }
done
# ScreenSaver.framework gives legacy modules a sandbox HOME, separate from the
# wallpaper app. Copy any existing local models and settings into that sandbox
# without replacing existing files.
if command -v python3 >/dev/null; then
    python3 "$ROOT/tools/seed_macos_screensaver.py" "$MODELS" "$SETTINGS" "$SAVER_SUPPORT" || \
        echo "Screensaver model setup needs attention; see macos/README.md." >&2
else
    echo "Python 3 is needed to copy local models into the screensaver sandbox; see macos/README.md." >&2
fi
mkdir -p "$(dirname "$APP_DEST")" "$(dirname "$SAVER_DEST")"
ditto "$ROOT/build/macos/FURIA-LWP.app" "$APP_DEST"
ditto "$ROOT/build/macos/FURIA-LWP.saver" "$SAVER_DEST"
echo "Installed wallpaper: $APP_DEST"
echo "Installed screensaver: $SAVER_DEST (select FURIA-LWP in System Settings > Screen Saver)"
