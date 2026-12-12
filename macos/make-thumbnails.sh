#!/usr/bin/env bash
# Generate picker artwork locally; downloaded models and rendered images stay untracked.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
[[ $# == 2 ]] || { echo "usage: bash macos/make-thumbnails.sh <furia-lwp binary> <resources>" >&2; exit 1; }
BIN=$1
RESOURCES=$2
mkdir -p "$ROOT/build"
THUMBNAIL_TEMP=$(mktemp -d "$ROOT/build/thumbnail.XXXXXX")
trap 'rm -rf "$THUMBNAIL_TEMP"' EXIT
IMAGE=${FURIA_THUMBNAIL_IMAGE:--}
if [[ $IMAGE == - ]]; then
    MODEL=${FURIA_THUMBNAIL_MODEL:-"${FURY_MODELS_DIR:-"$HOME/Library/Application Support/FURIA-LWP/models"}/Fury/feisar_c1.points2"}
    if [[ -f $MODEL ]]; then
        cat > "$THUMBNAIL_TEMP/settings.ini" <<'EOF'
[display]
glitch=0
[effects]
start_effect=0
paths_static=1
paths_morph=0
paths_dynamic=0
camera_motion=0
scanlines=0
EOF
        if FURY_SETTINGS_INI="$THUMBNAIL_TEMP/settings.ini" FURY_MODELS_DIR="$THUMBNAIL_TEMP/models" FURY_DATA_DIR="$ROOT/data" \
            "$BIN" --shot "$THUMBNAIL_TEMP/ship.png" --frames 240 --res 720 --model "$MODEL" >"$THUMBNAIL_TEMP/render.log" 2>&1; then
            IMAGE=$THUMBNAIL_TEMP/ship.png
        else
            echo "Ship thumbnail unavailable; using FURIA-LWP artwork." >&2
        fi
    fi
fi
swift "$ROOT/macos/make-thumbnails.swift" "$IMAGE" "$RESOURCES"
