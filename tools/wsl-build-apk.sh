#!/usr/bin/env bash
set -euo pipefail

ROOT="$HOME/android-tools"
export JAVA_HOME="$ROOT/jdk17"
export ANDROID_HOME="$ROOT/sdk"
export PATH="$JAVA_HOME/bin:$PATH"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$(cd "$SCRIPT_DIR/.." && pwd)"
NDK="$ANDROID_HOME/ndk/28.2.13676358"
BT="$ANDROID_HOME/build-tools/35.0.0"
CMAKE="$ANDROID_HOME/cmake/3.22.1/bin/cmake"
NINJA="$ANDROID_HOME/cmake/3.22.1/bin/ninja"
ANDROID_JAR="$ANDROID_HOME/platforms/android-35/android.jar"
GLSLC="$NDK/shader-tools/linux-x86_64/glslc"

OUT_WORK="$HOME/build-usb-display-direct"
rm -rf "$OUT_WORK"
mkdir -p "$OUT_WORK/cmake" "$OUT_WORK/classes" "$OUT_WORK/dex" "$OUT_WORK/apk_stage/lib/arm64-v8a"

echo "=== 1. Compile SPIR-V shaders -> blit_shaders.h ==="
VERT_C=$("$GLSLC" -O -mfmt=c "$SRC/app/src/main/cpp/blit.vert" -o -)
FRAG_C=$("$GLSLC" -O -mfmt=c "$SRC/app/src/main/cpp/blit.frag" -o -)
cat > "$SRC/app/src/main/cpp/blit_shaders.h" << EOF
#pragma once
#include <stdint.h>

static const uint32_t kBlitVertSpv[] = $VERT_C;

static const uint32_t kBlitFragSpv[] = $FRAG_C;
EOF

echo "=== 2. Build native libusbdisplay.so (arm64-v8a, android-29) ==="
"$CMAKE" -S "$SRC/app/src/main/cpp" -B "$OUT_WORK/cmake" \
  -G Ninja \
  -DCMAKE_MAKE_PROGRAM="$NINJA" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-29 \
  -DCMAKE_BUILD_TYPE=Release
"$CMAKE" --build "$OUT_WORK/cmake"

cp "$OUT_WORK/cmake/libusbdisplay.so" "$OUT_WORK/apk_stage/lib/arm64-v8a/libusbdisplay.so"
cp "$SRC/app/src/main/cpp/third_party/pyrowave/arm64-v8a/libpyrowave-shared.so" \
   "$OUT_WORK/apk_stage/lib/arm64-v8a/libpyrowave-shared.so"

echo "=== 2b. Build native arm64 evdev grabber -> pw-input-grab ==="
CLANG_AARCH64="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang"
"$CLANG_AARCH64" -O2 -Wall -Wextra "$SRC/app/src/main/cpp/pw_input_grab.c" -o "$OUT_WORK/pw-input-grab"
cp -f "$OUT_WORK/pw-input-grab" "$SRC/pw-input-grab"
ls -lh "$SRC/pw-input-grab"

echo "=== 3. Compile Java sources -> classes.dex ==="
javac --release 11 -encoding UTF-8 \
  -classpath "$ANDROID_JAR" \
  -d "$OUT_WORK/classes" \
  "$SRC"/app/src/main/java/org/pyrowave/usbdisplay/*.java

CLASS_FILES=$(find "$OUT_WORK/classes" -name '*.class')
"$BT/d8" --min-api 29 --lib "$ANDROID_JAR" --output "$OUT_WORK/dex" $CLASS_FILES
cp "$OUT_WORK/dex/classes.dex" "$OUT_WORK/apk_stage/classes.dex"

echo "=== 4. Package, align & sign APK ==="
# AGP injects package from build.gradle namespace; inject into staged manifest for direct aapt2.
sed 's|<manifest |<manifest package="org.pyrowave.usbdisplay" |' \
  "$SRC/app/src/main/AndroidManifest.xml" > "$OUT_WORK/AndroidManifest.xml"
"$BT/aapt2" link \
  -I "$ANDROID_JAR" \
  --manifest "$OUT_WORK/AndroidManifest.xml" \
  -A "$SRC/app/src/main/assets" \
  --min-sdk-version 29 \
  --target-sdk-version 35 \
  --version-code 6 \
  --version-name 1.5 \
  -o "$OUT_WORK/unaligned.apk"

# Add classes.dex (deflated) and native .so libraries (stored uncompressed for 4K mmap alignment).
python3 - "$OUT_WORK/unaligned.apk" "$OUT_WORK/apk_stage" << 'PY'
import pathlib, sys, zipfile
apk_path = pathlib.Path(sys.argv[1])
stage = pathlib.Path(sys.argv[2])
with zipfile.ZipFile(apk_path, 'a') as zf:
    zf.write(stage / 'classes.dex', 'classes.dex', compress_type=zipfile.ZIP_DEFLATED)
    for so in sorted((stage / 'lib/arm64-v8a').glob('*.so')):
        zf.write(so, f'lib/arm64-v8a/{so.name}', compress_type=zipfile.ZIP_STORED)
PY

"$BT/zipalign" -p -f 4 "$OUT_WORK/unaligned.apk" "$OUT_WORK/aligned.apk"

KS="$HOME/.android/debug.keystore"
mkdir -p "$(dirname "$KS")"
if [ ! -f "$KS" ]; then
  keytool -genkeypair -v -keystore "$KS" -storepass android -alias androiddebugkey \
    -keypass android -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi

"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android \
  --out "$OUT_WORK/app-debug.apk" "$OUT_WORK/aligned.apk"
"$BT/apksigner" verify "$OUT_WORK/app-debug.apk"

mkdir -p "$SRC/app/build/outputs/apk/debug"
cp -f "$OUT_WORK/app-debug.apk" "$SRC/app/build/outputs/apk/debug/app-debug.apk"
cp -f "$OUT_WORK/app-debug.apk" "$SRC/usb-display-debug.apk"

if [ -d "$SRC/android/usb-display/app/src/main" ]; then
  cp -a "$SRC/app/src/main/cpp/." "$SRC/android/usb-display/app/src/main/cpp/"
  cp -a "$SRC/app/src/main/java/." "$SRC/android/usb-display/app/src/main/java/"
  cp -f "$OUT_WORK/app-debug.apk" "$SRC/android/usb-display/usb-display-debug.apk"
fi

echo "=== APK BUILT SUCCESSFULLY ==="
ls -lh "$SRC/usb-display-debug.apk"
