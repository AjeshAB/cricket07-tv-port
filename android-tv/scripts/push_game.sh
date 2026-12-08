#!/bin/sh
# Copies your Cricket 07 files to an Android TV over adb.
#   scripts/push_game.sh <folder> [device]
# <folder> is either an installed game (Data/, Audio/, Cricket07.exe) or the disc / ISO contents
# (0en-uk_compressed.zip, 1en-uk_compressed.zip, Crack/cricket07.exe). Disc archives are unpacked on
# this computer first (they store Windows paths), into a temporary folder that is removed afterwards.
#
# Connect first: on the TV, Settings > Device Preferences > About > tap Build 7 times, then Developer
# options > USB / Network debugging; then `adb connect <tv-ip>:5555` and accept the prompt on the TV.
set -e
SRC=${1:?usage: push_game.sh <game-or-disc-folder> [adb-serial]}
[ -n "$2" ] && export ANDROID_SERIAL="$2"
PKG=com.cricket07.tvport
DEST=/sdcard/Android/data/$PKG/files/cricket07/game
EXE_SIZE=4354048

adb get-state >/dev/null || { echo "no TV connected: adb connect <tv-ip>:5555"; exit 1; }
adb shell pm path "$PKG" >/dev/null 2>&1 || echo "note: $PKG is not installed yet; installing it first is fine either way"

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/c07tv.XXXXXX"); export STAGE
trap 'rm -rf "$STAGE"' EXIT INT TERM

# executable: prefer one of the expected size (the disc's Crack/cricket07.exe is)
EXE=
for f in $(find "$SRC" -maxdepth 3 -type f \( -iname cricket07.exe -o -iname cricket07.cracked.exe \) | tr ' ' '\a'); do
    f=$(echo "$f" | tr '\a' ' ')
    sz=$(wc -c < "$f" | tr -d ' ')
    if [ "$sz" = "$EXE_SIZE" ]; then EXE=$f; break; fi
    [ -z "$EXE" ] && EXE=$f
done
[ -n "$EXE" ] || { echo "no Cricket07.exe under $SRC"; exit 1; }
[ "$(wc -c < "$EXE" | tr -d ' ')" = "$EXE_SIZE" ] || echo "warning: $EXE is not the $EXE_SIZE-byte build the app is compiled from"
cp "$EXE" "$STAGE/Cricket07.exe"

DATA=$(find "$SRC" -maxdepth 3 -type f -ipath '*/data/data.gob' | head -1)
if [ -n "$DATA" ]; then
    ROOT=$(dirname "$(dirname "$DATA")")
    for d in "$ROOT"/[Dd][Aa][Tt][Aa] "$ROOT"/[Aa][Uu][Dd][Ii][Oo]; do [ -d "$d" ] && cp -R "$d" "$STAGE/"; done
else
    ZIPS=$(find "$SRC" -maxdepth 3 -type f -iname '*_compressed.zip')
    [ -n "$ZIPS" ] || { echo "no Data/data.gob and no *_compressed.zip under $SRC"; exit 1; }
    echo "unpacking disc archives…"
    find "$SRC" -maxdepth 3 -type f -iname '*_compressed.zip' -print0 | xargs -0 python3 -I -c '
import sys, zipfile, os
stage = os.environ["STAGE"]
for z in sys.argv[1:]:
    with zipfile.ZipFile(z) as zf:
        for i in zf.infolist():
            name = i.filename.replace("\\", "/").lstrip("/")
            low = name.lower()
            if i.is_dir() or ".." in name.split("/") or not (low.startswith("data/") or low.startswith("audio/")):
                continue
            out = os.path.join(stage, name)
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with zf.open(i) as s, open(out, "wb") as d:
                while True:
                    b = s.read(1 << 20)
                    if not b: break
                    d.write(b)
            print("  " + name)
' 
fi

# adb push straight into Android/data fails on Android 11 ("remote fchown failed: Operation not
# permitted": adb sets ownership after writing, which the FUSE layer refuses for another app's
# folder). So push to /data/local/tmp and copy across on the device; cp does not chown.
TMP=/data/local/tmp/c07tv-push
echo "pushing $(du -sh "$STAGE" | cut -f1) to the TV …"
adb shell rm -rf "$TMP"
adb push "$STAGE/." "$TMP/" || { echo "adb push failed"; exit 1; }
echo "moving into $DEST …"
adb shell "rm -rf '$DEST' && mkdir -p '$DEST' && cp -r '$TMP'/. '$DEST'/ && rm -rf '$TMP'" || { echo "copy on the TV failed"; exit 1; }
for f in Cricket07.exe Data/data.gob Data/motion/script.big Audio/pbp.big; do
    adb shell "[ -s '$DEST/$f' ]" || { echo "missing on the TV after copy: $f"; exit 1; }
done
adb shell ls -l "$DEST"
# the folder was replaced above: put the game code back if this checkout has built it
if ls "$(dirname "$0")/../app/build/outputs/game-code"/libgame-*.so >/dev/null 2>&1; then
    sh "$(dirname "$0")/push_game_code.sh"
else
    echo "note: no game code built here; the TV also needs libgame-<abi>.so (scripts/build_apk.sh, push_game_code.sh)"
fi
echo "done: open Cricket 07 TV and press Play"
