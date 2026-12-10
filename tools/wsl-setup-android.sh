#!/usr/bin/env bash
set -euo pipefail

ROOT="$HOME/android-tools"
TMP="$ROOT/tmp"
mkdir -p "$ROOT/sdk/cmdline-tools" "$TMP"

extract_zip() {
  local zip_path="$1"
  local dest_dir="$2"
  if command -v unzip >/dev/null 2>&1; then
    unzip -q "$zip_path" -d "$dest_dir"
  else
    python3 - "$zip_path" "$dest_dir" << 'PY'
import os, stat, sys, zipfile
zip_path, dest = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zip_path, 'r') as zf:
    for info in zf.infolist():
        target = os.path.join(dest, info.filename)
        mode = info.external_attr >> 16
        if stat.S_ISLNK(mode):
            os.makedirs(os.path.dirname(target), exist_ok=True)
            if os.path.lexists(target):
                os.unlink(target)
            os.symlink(zf.read(info).decode('utf-8'), target)
        elif info.is_dir():
            os.makedirs(target, exist_ok=True)
        else:
            os.makedirs(os.path.dirname(target), exist_ok=True)
            with zf.open(info, 'r') as src, open(target, 'wb') as dst:
                while True:
                    chunk = src.read(1024 * 1024)
                    if not chunk:
                        break
                    dst.write(chunk)
            if mode & 0o777:
                os.chmod(target, mode & 0o777)
PY
  fi
}

echo "=== 1. Check / Install Temurin JDK 17 (Tsinghua TUNA mirror) ==="
if [ ! -x "$ROOT/jdk17/bin/java" ]; then
  TUNA_DIR="https://mirrors.tuna.tsinghua.edu.cn/Adoptium/17/jdk/x64/linux/"
  TAR_NAME=$(curl -fsSL "$TUNA_DIR" | grep -oE 'OpenJDK17U-jdk_x64_linux_hotspot_[^"]+\.tar\.gz' | sort -V | tail -n1)
  echo "Downloading $TUNA_DIR$TAR_NAME"
  curl -fL --progress-bar "$TUNA_DIR$TAR_NAME" -o "$TMP/jdk17.tar.gz"
  rm -rf "$ROOT/jdk17" && mkdir -p "$ROOT/jdk17"
  tar -xzf "$TMP/jdk17.tar.gz" -C "$ROOT/jdk17" --strip-components=1
  rm -f "$TMP/jdk17.tar.gz"
fi
export JAVA_HOME="$ROOT/jdk17"
export PATH="$JAVA_HOME/bin:$PATH"
java -version

echo "=== 2. Check / Install Android cmdline-tools (Tencent Cloud mirror) ==="
if [ ! -x "$ROOT/sdk/cmdline-tools/latest/bin/sdkmanager" ]; then
  URL="https://mirrors.cloud.tencent.com/AndroidSDK/commandlinetools-linux-11076708_latest.zip"
  echo "Downloading $URL"
  curl -fL --progress-bar "$URL" -o "$TMP/cmdline-tools.zip" \
    || curl -fL --progress-bar "https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip" -o "$TMP/cmdline-tools.zip"
  rm -rf "$ROOT/sdk/cmdline-tools/latest" "$TMP/ct-extract"
  extract_zip "$TMP/cmdline-tools.zip" "$TMP/ct-extract"
  mv "$TMP/ct-extract/cmdline-tools" "$ROOT/sdk/cmdline-tools/latest"
  rm -rf "$TMP/cmdline-tools.zip" "$TMP/ct-extract"
fi

export ANDROID_HOME="$ROOT/sdk"
export PATH="$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
export TMPDIR="$TMP"
export SDKMANAGER_OPTS="-Djava.io.tmpdir=$TMP"

echo "=== 3. Install minimal SDK components ==="
yes | sdkmanager --sdk_root="$ANDROID_HOME" --licenses >/dev/null 2>&1 || true
sdkmanager --sdk_root="$ANDROID_HOME" \
  "platforms;android-35" \
  "build-tools;35.0.0" \
  "cmake;3.22.1"

if [ ! -d "$ANDROID_HOME/ndk/28.2.13676358/toolchains" ]; then
  echo "=== 3b. Install NDK 28.2.13676358 (r28c) via Tencent mirror ==="
  NDK_ZIP="$TMP/android-ndk-r28c-linux.zip"
  curl -fL --progress-bar "https://mirrors.cloud.tencent.com/AndroidSDK/android-ndk-r28c-linux.zip" -o "$NDK_ZIP" \
    || curl -fL --progress-bar "https://dl.google.com/android/repository/android-ndk-r28c-linux.zip" -o "$NDK_ZIP"
  rm -rf "$ANDROID_HOME/ndk/28.2.13676358" "$TMP/ndk-extract"
  mkdir -p "$ANDROID_HOME/ndk" "$TMP/ndk-extract"
  extract_zip "$NDK_ZIP" "$TMP/ndk-extract"
  mv "$TMP/ndk-extract/android-ndk-r28c" "$ANDROID_HOME/ndk/28.2.13676358"
  rm -rf "$NDK_ZIP" "$TMP/ndk-extract"
fi

echo "=== 4. Configure Aliyun Maven mirror for Gradle ==="
mkdir -p "$HOME/.gradle/init.d"
cat > "$HOME/.gradle/init.d/mirrors.gradle" << 'EOF'
allprojects {
    buildscript {
        repositories {
            maven { url "https://maven.aliyun.com/repository/google" }
            maven { url "https://maven.aliyun.com/repository/public" }
            maven { url "https://maven.aliyun.com/repository/gradle-plugin" }
        }
    }
    repositories {
        maven { url "https://maven.aliyun.com/repository/google" }
        maven { url "https://maven.aliyun.com/repository/public" }
    }
}
EOF

echo "=== TOOLCHAIN READY ==="
ls -la "$ANDROID_HOME"
