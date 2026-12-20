#!/bin/bash
# Shared environment for the LibertyRecomp Android scripts. Source it:
#   . os/android/scripts/env.sh
# Works on Linux and Git Bash on Windows; every path can be overridden from outside.

_scripts_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export APP_DIR="$(cd "$_scripts_dir/.." && pwd)"
export REPO="$(cd "$APP_DIR/../.." && pwd)"

if [ -z "${ANDROID_HOME:-}" ]; then
  if [ -n "${LOCALAPPDATA:-}" ]; then
    ANDROID_HOME="$(cygpath -u "$LOCALAPPDATA")/Android/Sdk"
  else
    ANDROID_HOME="$HOME/Android/Sdk"
  fi
fi
export ANDROID_HOME
export ANDROID_SDK_ROOT="$ANDROID_HOME"

if [ -z "${ANDROID_NDK:-}" ]; then
  if [ -n "${NDK_VER:-}" ] && [ -d "$ANDROID_HOME/ndk/$NDK_VER" ]; then
    ANDROID_NDK="$ANDROID_HOME/ndk/$NDK_VER"
  elif [ -d "$ANDROID_HOME/ndk/29.0.14206865" ]; then
    NDK_VER="29.0.14206865"
    ANDROID_NDK="$ANDROID_HOME/ndk/$NDK_VER"
  elif [ -d "$ANDROID_HOME/ndk" ]; then
    _latest_ndk="$(ls -1 "$ANDROID_HOME/ndk" 2>/dev/null | sort -V | tail -n1 || true)"
    if [ -n "$_latest_ndk" ] && [ -d "$ANDROID_HOME/ndk/$_latest_ndk" ]; then
      NDK_VER="$_latest_ndk"
      ANDROID_NDK="$ANDROID_HOME/ndk/$_latest_ndk"
    fi
  fi
fi
export NDK_VER="${NDK_VER:-30.0.16248370}"
export ANDROID_NDK="${ANDROID_NDK:-$ANDROID_HOME/ndk/$NDK_VER}"

if [ -z "${JAVA_HOME:-}" ]; then
  case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) JAVA_HOME="/c/Program Files/Android/Android Studio/jbr" ;;
    *)
      # Gradle 8.11.1 + AGP 8.7.x support JDK 17-23; prefer OpenJDK 21/17 over newer JBR (e.g. 25).
      for _jdk_dir in /usr/lib/jvm/java-21-openjdk-amd64 /usr/lib/jvm/java-17-openjdk-amd64 /usr/lib/jvm/openjdk-21 /usr/lib/jvm/openjdk-17; do
        if [ -x "$_jdk_dir/bin/java" ]; then
          JAVA_HOME="$_jdk_dir"
          break
        fi
      done
      if [ -z "${JAVA_HOME:-}" ] && command -v javac >/dev/null 2>&1; then
        JAVA_HOME="$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")"
      elif [ -z "${JAVA_HOME:-}" ] && [ -x /opt/android-studio/jbr/bin/java ]; then
        JAVA_HOME="/opt/android-studio/jbr"
      fi
      ;;
  esac
fi
export JAVA_HOME="${JAVA_HOME:-}"

case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) _host=windows-x86_64 ;;
  Darwin)               _host=darwin-x86_64 ;;
  *)                    _host=linux-x86_64 ;;
esac
export NDK_BIN="$ANDROID_NDK/toolchains/llvm/prebuilt/$_host/bin"
export NDK_SYSROOT_LIB="$ANDROID_NDK/toolchains/llvm/prebuilt/$_host/sysroot/usr/lib/aarch64-linux-android"

export BUILD_TYPE="${BUILD_TYPE:-Release}"
case "$BUILD_TYPE" in
  Release) _build_suffix=-release ;;
  *)       _build_suffix= ;;
esac
export BUILD_DIR="${BUILD_DIR:-$REPO/out/build/android-arm64$_build_suffix}"
# rexglue writes every binary of the build here (REX_PLATFORM linux-arm64).
export REX_OUT_DIR="$REPO/glue/rexglue-sdk-main/out/linux-arm64"
export JNILIBS="$APP_DIR/app/src/main/jniLibs/arm64-v8a"
export ASSETS="$APP_DIR/app/src/main/assets"

export PKG="${PKG:-com.hashcity}"
# The launcher; "--ez play true" makes it start the game at once.
export ACTIVITY="${ACTIVITY:-$PKG/.LauncherActivity}"
# The game runs in its own process.
export GAME_PROC="$PKG:game"
export FILES="${FILES:-/sdcard/gtaiv}"
export GAME_DIR="$FILES/HashCity/game"

if [ -n "${JAVA_HOME:-}" ]; then
  export PATH="$JAVA_HOME/bin:$ANDROID_HOME/platform-tools:$PATH"
else
  export PATH="$ANDROID_HOME/platform-tools:$PATH"
fi

# Whichever single device is attached, unless SERIAL is set.
if [ -z "${SERIAL:-}" ]; then
  _ready=$(adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1}')
  if [ "$(printf '%s\n' "$_ready" | grep -c .)" = "1" ]; then
    SERIAL="$_ready"
  fi
fi
export SERIAL="${SERIAL:-}"
# Git Bash rewrites arguments that look like POSIX paths (/sdcard/...) into
# Windows paths; adb must see them unchanged.
# ADB_TIMEOUT (seconds, optional) ends an adb call that hangs - run-as shells
# occasionally never return while the game is busy.
adbs() {
  local limit=()
  [ -n "${ADB_TIMEOUT:-}" ] && limit=(timeout "$ADB_TIMEOUT")
  if [ -n "$SERIAL" ]; then
    MSYS_NO_PATHCONV=1 "${limit[@]}" adb -s "$SERIAL" "$@"
  else
    MSYS_NO_PATHCONV=1 "${limit[@]}" adb "$@"
  fi
}
# Local file arguments for host tools/adb in native format.
winpath() {
  if command -v cygpath >/dev/null 2>&1; then
    cygpath -m "$1"
  else
    printf '%s\n' "$1"
  fi
}
