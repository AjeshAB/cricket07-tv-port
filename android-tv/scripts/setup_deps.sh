#!/bin/sh
# Fetches and builds the Android dependencies of the TV build (once):
#   - SDL2 (libSDL2.so + headers)       -> engine/third_party/sdl2-android[-armeabi-v7a]
#   - SDL2's Java glue (org.libsdl.app) -> android-tv/app/src/main/java/org/libsdl/app
#   - wgpu-native for Android           -> engine/third_party/wgpu-android[-armeabi-v7a]
# ABIS="arm64-v8a armeabi-v7a" (default: both). Many TV boxes run a 32-bit userspace on a 64-bit
# CPU, so the APK carries both libraries and Android picks the right one.
# The Java glue and libSDL2.so must come from the same SDL release, so both are taken from one tarball.
#
# Env: NDK (default: newest under $ANDROID_HOME/ndk), SDL_VERSION, WGPU_VERSION.
set -e
T=$(cd "$(dirname "$0")/.." && pwd)          # android-tv/
E=$(cd "$T/../engine" && pwd)
SDK=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}
NDK=${NDK:-$(ls -d "$SDK"/ndk/* 2>/dev/null | sort -V | tail -1)}
[ -d "$NDK" ] || { echo "set NDK to your Android NDK (r27+)"; exit 1; }
SDL_VERSION=${SDL_VERSION:-2.32.10}
# wgpu-native's C API changes between majors; v27 is what engine/host/render_wgpu.c is written against.
WGPU_VERSION=${WGPU_VERSION:-v27.0.4.1}
CMAKE=${CMAKE:-$(ls -d "$SDK"/cmake/*/bin/cmake 2>/dev/null | sort -V | tail -1)}
[ -x "$CMAKE" ] || CMAKE=cmake
WORK="$E/third_party/.dl"
mkdir -p "$WORK"

ABIS=${ABIS:-arm64-v8a armeabi-v7a}

# ---- SDL2 source (one release for the .so files and the Java glue)
SDL_SRC="$WORK/SDL2-$SDL_VERSION"
if [ ! -d "$SDL_SRC" ]; then
    curl -fL -o "$WORK/sdl.tgz" "https://github.com/libsdl-org/SDL/releases/download/release-$SDL_VERSION/SDL2-$SDL_VERSION.tar.gz"
    tar xzf "$WORK/sdl.tgz" -C "$WORK"
fi
JAVA_DST="$T/app/src/main/java/org/libsdl/app"
mkdir -p "$JAVA_DST"
cp "$SDL_SRC"/android-project/app/src/main/java/org/libsdl/app/*.java "$JAVA_DST/"
# Controller buttons re-injected by TV firmware or key-filtering apps arrive from a virtual device
# (id -1); hand them to the real game controller (see the patch header)
patch -d "$JAVA_DST" -p1 < "$T/patches/sdl-gamepad-virtual-device.patch"
echo "SDL2 $SDL_VERSION Java glue: $JAVA_DST"

for ABI in $ABIS; do
    case "$ABI" in
    arm64-v8a) SFX=; WARCH=aarch64 ;;
    armeabi-v7a) SFX=-$ABI; WARCH=armv7 ;;
    *) echo "unknown ABI $ABI"; exit 1 ;;
    esac

    OUT="$E/third_party/sdl2-android$SFX"
    if [ ! -f "$OUT/lib/libSDL2.so" ]; then
        BLD="$WORK/sdl-build-$ABI"
        "$CMAKE" -S "$SDL_SRC" -B "$BLD" -G "Unix Makefiles" \
            -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
            -DANDROID_ABI="$ABI" -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release \
            -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF \
            -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-z,max-page-size=16384"
        "$CMAKE" --build "$BLD" -j 8
        mkdir -p "$OUT/lib" "$OUT/include/SDL2"
        cp "$BLD/libSDL2.so" "$OUT/lib/"
        cp "$SDL_SRC"/include/*.h "$OUT/include/SDL2/"
        cp "$BLD"/include/SDL2/*.h "$OUT/include/SDL2/" 2>/dev/null || true
        cp "$BLD"/include-config-*/SDL2/*.h "$OUT/include/SDL2/" 2>/dev/null || true
    fi
    echo "SDL2 $ABI: $OUT"

    W="$E/third_party/wgpu-android$SFX"
    if [ ! -f "$W/lib/libwgpu_native.a" ]; then
        curl -fL -o "$WORK/wgpu-$ABI.zip" \
            "https://github.com/gfx-rs/wgpu-native/releases/download/$WGPU_VERSION/wgpu-android-$WARCH-release.zip"
        rm -rf "$W"; mkdir -p "$W"
        unzip -q "$WORK/wgpu-$ABI.zip" -d "$W"
    fi
    echo "wgpu-native $WGPU_VERSION $ABI: $W"
done
