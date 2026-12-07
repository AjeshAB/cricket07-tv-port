#!/bin/sh
# Translates YOUR Cricket07.exe to C (engine/out_all/), the input build_apk.sh compiles for Android.
# This is the translation half of engine/build.sh without its macOS build, so it needs no desktop
# wgpu or SDL. Run once per executable (a few minutes; Ghidra's analysis is the slow part).
#   scripts/translate.sh /path/to/Cricket07.exe
# Needs: Ghidra 12 (GHIDRA=/path/to/ghidra_12.x_PUBLIC), a JDK for it, and Python 3 with capstone
# and pefile (scripts/translate.sh makes a private venv for those under engine/third_party/.venv).
set -e
EXE=${1:?usage: translate.sh /path/to/Cricket07.exe}
EXE=$(cd "$(dirname "$EXE")" && pwd)/$(basename "$EXE")
T=$(cd "$(dirname "$0")/.." && pwd)
E=$(cd "$T/../engine" && pwd)
GHIDRA=${GHIDRA:?set GHIDRA to your Ghidra 12 folder (https://ghidra-sre.org)}

SZ=$(wc -c < "$EXE" | tr -d ' ')
[ "$SZ" = 4354048 ] || echo "warning: $EXE is $SZ bytes; the tested unprotected build is 4354048 (Crack/cricket07.exe on the disc)"

V="$E/third_party/.venv"
[ -x "$V/bin/python3" ] || python3 -m venv "$V"
"$V/bin/python3" -c "import capstone, pefile" 2>/dev/null || "$V/bin/pip" -q install capstone pefile

mkdir -p "$E/work" "$E/build"
FUNCS="$E/work/functions.json"
[ -f "$FUNCS" ] || GHIDRA="$GHIDRA" "$E/ghidra/export.sh" "$EXE" "$FUNCS"
"$V/bin/python3" -I "$E/ghidra/merge-extra.py" "$FUNCS" "$E/ghidra/extra-functions.json" "$E/build/functions-merged.json"
"$V/bin/python3" -I "$E/translator/x86toc.py" "$EXE" "$E/build/functions-merged.json" "$E/out_all" --all --per-file 300 | head -1
echo "translated: $(ls "$E/out_all"/*.c | wc -l | tr -d ' ') files in engine/out_all -- next: scripts/build_apk.sh"
