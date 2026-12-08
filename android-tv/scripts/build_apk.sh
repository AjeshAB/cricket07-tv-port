#!/bin/sh
# Builds the Android TV APK.
#   1. engine/build.sh (or the translator) must have produced engine/out_all/ from YOUR Cricket07.exe
#      -- see engine/README.md (Ghidra export, then translation).
#   2. scripts/setup_deps.sh once.
#   3. this script: builds libcricket.so with the Cricket 07 profile, stages both .so files and runs
#      Gradle. Output: android-tv/app/build/outputs/apk/<type>/app-<type>.apk
# Env: NDK (as setup_deps.sh), BUILD_TYPE=release|debug (default release), INSTALL=1 to adb install,
#      ABIS (default "arm64-v8a armeabi-v7a": one APK that runs on 64- and 32-bit TV boxes),
#      GRADLE_ARGS (extra Gradle arguments, e.g. "-PversionName=1.2 -PversionCode=12").
set -e
T=$(cd "$(dirname "$0")/.." && pwd)
E=$(cd "$T/../engine" && pwd)
SDK=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}
export NDK=${NDK:-$(ls -d "$SDK"/ndk/* 2>/dev/null | sort -V | tail -1)}
BUILD_TYPE=${BUILD_TYPE:-release}

[ -d "$E/out_all" ] || { echo "engine/out_all/ is missing: translate your Cricket07.exe first (engine/README.md)"; exit 1; }
[ -f "$T/app/src/main/java/org/libsdl/app/SDLActivity.java" ] || { echo "run scripts/setup_deps.sh first"; exit 1; }

ABIS=${ABIS:-arm64-v8a armeabi-v7a}
rm -rf "$T/app/src/main/jniLibs"
for ABI in $ABIS; do
    case "$ABI" in arm64-v8a) SFX= ;; *) SFX=-$ABI ;; esac
    ABI=$ABI PROFILE="$T/profile/cricket07.h" SDL2="$E/third_party/sdl2-android$SFX" \
        WGPU="$E/third_party/wgpu-android$SFX" "$E/build_android.sh"
    J="$T/app/src/main/jniLibs/$ABI"
    mkdir -p "$J"
    cp "$E/build_android/lib/$ABI/libcricket.stripped.so" "$J/libcricket.so"
    cp "$E/third_party/sdl2-android$SFX/lib/libSDL2.so" "$J/libSDL2.so"
done

[ -f "$T/local.properties" ] || echo "sdk.dir=$SDK" > "$T/local.properties"
cd "$T"
TASK=assemble$(echo "$BUILD_TYPE" | cut -c1 | tr a-z A-Z)$(echo "$BUILD_TYPE" | cut -c2-)
if [ -x ./gradlew ]; then ./gradlew "$TASK" $GRADLE_ARGS; else gradle "$TASK" $GRADLE_ARGS; fi
APK="$T/app/build/outputs/apk/$BUILD_TYPE/app-$BUILD_TYPE.apk"
echo "APK: $APK"
[ "${INSTALL:-0}" = 1 ] && adb install -r "$APK"
exit 0
