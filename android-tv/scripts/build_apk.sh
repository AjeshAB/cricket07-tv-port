#!/bin/sh
# Builds the Android TV APK and, when engine/out_all/ exists, the game code that goes with the game files.
#   1. scripts/setup_deps.sh once.
#   2. this script: builds libcricket.so (the engine) with the Cricket 07 profile, stages it with
#      libSDL2.so and runs Gradle. Output: android-tv/app/build/outputs/apk/<type>/app-<type>.apk
#   3. if engine/out_all/ exists (engine/build.sh or the translator made it from YOUR Cricket07.exe,
#      see engine/README.md), also libgame.so per ABI -> android-tv/app/build/outputs/game-code/
#      libgame-<abi>.so. Put those next to Cricket07.exe when importing, or scripts/push_game_code.sh.
#   The APK itself holds no game code, so it can be published; the game code never should be.
# Env: NDK (as setup_deps.sh), BUILD_TYPE=release|debug (default release), INSTALL=1 to adb install,
#      ABIS (default "arm64-v8a armeabi-v7a": one APK that runs on 64- and 32-bit TV boxes),
#      GRADLE_ARGS (extra Gradle arguments, e.g. "-PversionName=1.2 -PversionCode=12"),
#      BUNDLE_GAME=1 to put libgame.so inside the APK instead (a private all-in-one build).
set -e
T=$(cd "$(dirname "$0")/.." && pwd)
E=$(cd "$T/../engine" && pwd)
SDK=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}
export NDK=${NDK:-$(ls -d "$SDK"/ndk/* 2>/dev/null | sort -V | tail -1)}
BUILD_TYPE=${BUILD_TYPE:-release}

[ -d "$E/out_all" ] || echo "note: engine/out_all/ is missing, so no game code is built (the APK is the same)"
[ -f "$T/app/src/main/java/org/libsdl/app/SDLActivity.java" ] || { echo "run scripts/setup_deps.sh first"; exit 1; }

ABIS=${ABIS:-arm64-v8a armeabi-v7a}
rm -rf "$T/app/src/main/jniLibs"
GC="$T/app/build/outputs/game-code"
rm -rf "$GC"
for ABI in $ABIS; do
    case "$ABI" in arm64-v8a) SFX= ;; *) SFX=-$ABI ;; esac
    ABI=$ABI PROFILE="$T/profile/cricket07.h" SDL2="$E/third_party/sdl2-android$SFX" \
        WGPU="$E/third_party/wgpu-android$SFX" "$E/build_android.sh"
    J="$T/app/src/main/jniLibs/$ABI"
    mkdir -p "$J"
    cp "$E/build_android/lib/$ABI/libcricket.stripped.so" "$J/libcricket.so"
    cp "$E/third_party/sdl2-android$SFX/lib/libSDL2.so" "$J/libSDL2.so"
    G="$E/build_android/lib/$ABI/libgame.stripped.so"
    if [ -f "$G" ]; then
        if [ "${BUNDLE_GAME:-0}" = 1 ]; then cp "$G" "$J/libgame.so"
        else mkdir -p "$GC"; cp "$G" "$GC/libgame-$ABI.so"; fi
    fi
done

[ -f "$T/local.properties" ] || echo "sdk.dir=$SDK" > "$T/local.properties"
cd "$T"
TASK=assemble$(echo "$BUILD_TYPE" | cut -c1 | tr a-z A-Z)$(echo "$BUILD_TYPE" | cut -c2-)
if [ -x ./gradlew ]; then ./gradlew "$TASK" $GRADLE_ARGS; else gradle "$TASK" $GRADLE_ARGS; fi
APK="$T/app/build/outputs/apk/$BUILD_TYPE/app-$BUILD_TYPE.apk"
echo "APK: $APK"
[ -d "$GC" ] && echo "game code (keep private): $(ls "$GC"/*.so | tr '\n' ' ')"
[ "${INSTALL:-0}" = 1 ] && adb install -r "$APK"
exit 0
