#!/bin/sh
# Copies the game code (libgame-<abi>.so from scripts/build_apk.sh) into the game folder on an
# Android TV over adb, next to Cricket07.exe. The app picks the file for its ABI at the next start.
#   scripts/push_game_code.sh [adb-serial]
set -e
T=$(cd "$(dirname "$0")/.." && pwd)
[ -n "$1" ] && export ANDROID_SERIAL="$1"
PKG=com.cricket07.tvport
DEST=/sdcard/Android/data/$PKG/files/cricket07/game
GC="$T/app/build/outputs/game-code"
ls "$GC"/libgame-*.so >/dev/null 2>&1 || { echo "no game code in $GC: run scripts/build_apk.sh with engine/out_all/ present"; exit 1; }
adb get-state >/dev/null || { echo "no TV connected: adb connect <tv-ip>:5555"; exit 1; }
adb shell "mkdir -p '$DEST'"
for f in "$GC"/libgame-*.so; do
    n=$(basename "$f")
    # adb push into Android/data fails on chown (see push_game.sh): stage in /data/local/tmp, then cp
    adb push "$f" "/data/local/tmp/$n" >/dev/null
    adb shell "cp /data/local/tmp/$n '$DEST/$n' && rm /data/local/tmp/$n"
    echo "  $n"
done
echo "game code copied to $DEST"
