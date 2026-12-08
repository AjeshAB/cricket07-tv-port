#!/bin/sh
# Android build: compiles the recompiled code (translator output from build.sh), the runtime and the
# Windows API layer to a native arm64 shared library for the Micky's Games app.
#   ./build_android.sh   -> build_android/lib/arm64-v8a/libcricket.so
#
# Unlike build.sh this produces no executable: SDLActivity loads libcricket.so and calls SDL_main
# (host/main_android.c). Only changed files are recompiled.
#
# Two libraries: libcricket.so is the engine (runtime + Windows API layer, no game code) and goes in
# the APK; libgame.so is the translated game code from out_all/ and travels with the player's game
# files (the app loads it at start, host/main_android.c). Without out_all/ only libcricket.so is built.
#
# NDK, SDL2 and WGPU override the toolchain and library locations. PROFILE=path/to/profile.h picks
# the game profile, as for build.sh. ABI=armeabi-v7a builds the 32-bit library instead, for the many
# Android TV boxes that run a 32-bit userspace on a 64-bit CPU (`adb shell getprop
# ro.product.cpu.abilist` without arm64-v8a); its SDL2/wgpu default to third_party/*-android-armeabi-v7a.
set -e
R=$(cd "$(dirname "$0")" && pwd)
NDK=${NDK:?set NDK to your Android NDK folder (r27+)}
ABI=${ABI:-arm64-v8a}
case "$ABI" in
arm64-v8a)   TRIPLE=aarch64-linux-android; SFX=; ARCHFLAGS= ;;
armeabi-v7a) TRIPLE=armv7a-linux-androideabi; SFX=-$ABI
             # clang ignores -frounding-math here; fesetround still takes effect at run time, and the
             # browser build (no rounding modes at all) shows the game does not depend on it
             ARCHFLAGS="-mfpu=neon -mthumb -Wno-unsupported-floating-point-opt" ;;
*) echo "ABI must be arm64-v8a or armeabi-v7a"; exit 1 ;;
esac
SDL2=${SDL2:-$R/third_party/sdl2-android$SFX}    # include/ + lib/libSDL2.so for $ABI
WGPU=${WGPU:-$R/third_party/wgpu-android$SFX}    # include/ + lib/libwgpu_native.a for $ABI
API=${API:-26}                                   # matches the app's --min-sdk-version

HOST=$(ls "$NDK/toolchains/llvm/prebuilt" | head -1)
CC="$NDK/toolchains/llvm/prebuilt/$HOST/bin/clang"
[ -x "$CC" ] || { echo "no clang at $CC"; exit 1; }
TARGET="--target=$TRIPLE$API $ARCHFLAGS"

OPT=${OPT:--O2}
# -frounding-math: the x87 rounding mode is mirrored into the host FPU at runtime, as on the desktop.
# -ffp-contract=off: aarch64 would otherwise fuse a*b+c into a single FMADD (one rounding). Neither
# x86-64 baseline SSE2 nor wasm can do that, so leaving it on makes this build's floating point
# disagree with every other target -- which breaks lockstep netplay against a desktop or browser peer.
FPFLAGS="-frounding-math -ffp-contract=off"
OUT=out_all
B="$R/build_android"
OBJ="$B/obj$SFX"; HOSTO="$B/host$SFX"     # per-ABI objects; arm64 keeps the original folders
mkdir -p "$OBJ" "$HOSTO" "$B/lib/$ABI"
# The profile is copied next to the objects and included by bare name: a -D carrying its absolute path
# split apart at the first space when the checkout lives under a folder like "Game Files".
PFLAG=; rm -f "$HOSTO/rc_profile.h"
if [ -n "$PROFILE" ]; then cp "$PROFILE" "$HOSTO/rc_profile.h"; PFLAG='-DRC_PROFILE="rc_profile.h"'; fi
cd "$R"
CFLAGS="$TARGET $OPT $FPFLAGS -fPIC -w"
export CC CFLAGS OUT B OBJ
# Ties a libgame.so to the runtime it was compiled against (checked when the app loads it).
ENGINE_ID=$(cat runtime/runtime.h | shasum | cut -c1-16)
GAME=0; [ -d "$OUT" ] && GAME=1
[ $GAME = 1 ] || echo "no $OUT/: building the engine only (libgame.so needs build.sh or the translator first)"

if [ $GAME = 1 ]; then

# generated code: one object per translator output file, rebuilt when the source or flags change
ls $OUT/*.c | while read f; do
    b=$(basename "$f" .c)
    h=$( (cat "$f"; echo "$CFLAGS") | shasum | cut -c1-40)
    if [ ! -f "$OBJ/$b.o" ] || [ "$(cat "$OBJ/$b.hash" 2>/dev/null)" != "$h" ]; then echo "$f $b $h"; fi
done | xargs -r -P 10 -L 1 sh -c '"$CC" $CFLAGS -Iruntime -I"$OUT" -c "$0" -o "$OBJ/$1.o" && echo "$2" > "$OBJ/$1.hash" && echo "  compiled $1"'
for o in "$OBJ"/*.o; do [ -f "$OUT/$(basename "$o" .o).c" ] || rm -f "$o" "${o%.o}.hash"; done
fi

# runtime
"$CC" $CFLAGS -Iruntime -c runtime/runtime.c -o "$HOSTO/runtime.rt.o"
"$CC" $CFLAGS -Iruntime -c runtime/interp.c  -o "$HOSTO/interp.rt.o"

# Windows API layer. window.c (Metal/Objective-C) and watch.c (mach exception ports) are macOS-only;
# window_android.c and main_android.c replace them. main.c still provides rc_boot().
for f in host/*.c; do
    case "$(basename "$f")" in window.c|watch.c|web.c) continue ;; esac
    "$CC" $TARGET $OPT $FPFLAGS -fPIC -Wall -Wno-unused-function -Wno-misleading-indentation \
        -DRC_GAME_DYNAMIC -DRC_ENGINE_ID=\"$ENGINE_ID\" -c -Iruntime -Ihost $PFLAG -I"$HOSTO" -I"$WGPU/include" -I"$SDL2/include" "$f" \
        -o "$HOSTO/$(basename "$f" .c).o" || exit 1
done

# wgpu-native's static library carries Rust compiler-builtins' __aeabi_memcpy/memset family (armv7).
# They are weak, but a definition in an archive still beats libc's, so every aligned copy the compiler
# emits for the game code went through Rust's word-at-a-time loops instead of bionic's NEON ones:
# about 16% of the game thread on a TV box's Cortex-A55. A copy with those symbols renamed keeps
# wgpu on its own versions and gives everything else libc's.
WGPU_A="$WGPU/lib/libwgpu_native.a"
if [ "$ABI" = armeabi-v7a ]; then
    FIXED="$HOSTO/libwgpu_native.libcmem.a"
    if [ ! -f "$FIXED" ] || [ "$WGPU_A" -nt "$FIXED" ]; then
        RENAMES=
        for s in memcpy memcpy4 memcpy8 memmove memmove4 memmove8 memset memset4 memset8 memclr memclr4 memclr8; do
            RENAMES="$RENAMES --redefine-sym=__aeabi_$s=__rust_cb_aeabi_$s"
        done
        "$NDK/toolchains/llvm/prebuilt/$HOST/bin/llvm-objcopy" $RENAMES "$WGPU_A" "$FIXED.tmp" && mv -f "$FIXED.tmp" "$FIXED" || exit 1
    fi
    WGPU_A="$FIXED"
fi

# The engine library: SDLActivity dlopens it and calls SDL_main. Its soname is what libgame.so's
# DT_NEEDED names, so the already-loaded copy is the one libgame.so binds to.
"$CC" $TARGET -shared -o "$B/lib/$ABI/libcricket.so.tmp" -Wl,-soname,libcricket.so \
    "$HOSTO"/*.o \
    "$WGPU_A" -L"$SDL2/lib" -lSDL2 \
    -lm -lz -landroid -llog -lvulkan -lEGL -lGLESv3 -ldl $([ "$ABI" = armeabi-v7a ] && echo -latomic) \
    -Wl,--build-id=sha1 -Wl,-z,max-page-size=16384
mv -f "$B/lib/$ABI/libcricket.so.tmp" "$B/lib/$ABI/libcricket.so"
echo "built build_android/lib/$ABI/libcricket.so ($(du -h "$B/lib/$ABI/libcricket.so" | cut -f1))"

# A stripped copy is what ships; keep the unstripped one for symbolising crashes.
"$NDK/toolchains/llvm/prebuilt/$HOST/bin/llvm-strip" --strip-unneeded \
    -o "$B/lib/$ABI/libcricket.stripped.so" "$B/lib/$ABI/libcricket.so"
echo "stripped: $(du -h "$B/lib/$ABI/libcricket.stripped.so" | cut -f1)"

# The game code library. --no-undefined: every runtime symbol it uses must come from libcricket.so.
if [ $GAME = 1 ]; then
    printf 'const char rc_game_engine_id[] = "%s";\n' "$ENGINE_ID" > "$HOSTO/game_stamp.c"
    "$CC" $CFLAGS -c "$HOSTO/game_stamp.c" -o "$HOSTO/game_stamp.go"
    "$CC" $TARGET -shared -o "$B/lib/$ABI/libgame.so.tmp" -Wl,-soname,libgame.so \
        "$OBJ"/*.o "$HOSTO/game_stamp.go" -L"$B/lib/$ABI" -lcricket -lm \
        -Wl,--no-undefined -Wl,--build-id=sha1 -Wl,-z,max-page-size=16384
    mv -f "$B/lib/$ABI/libgame.so.tmp" "$B/lib/$ABI/libgame.so"
    "$NDK/toolchains/llvm/prebuilt/$HOST/bin/llvm-strip" --strip-unneeded \
        -o "$B/lib/$ABI/libgame.stripped.so" "$B/lib/$ABI/libgame.so"
    echo "game code: build_android/lib/$ABI/libgame.so (stripped $(du -h "$B/lib/$ABI/libgame.stripped.so" | cut -f1), engine id $ENGINE_ID)"
else
    rm -f "$B/lib/$ABI/libgame.so" "$B/lib/$ABI/libgame.stripped.so"
fi
