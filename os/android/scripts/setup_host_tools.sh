#!/bin/bash
# Host shader tools the gta4-native override cache needs at build time.
#   - DXC: the copy bundled in tools/XenosRecomp (1.8.2407) crashes on the
#     Bink pixel shaders, so a newer official release is used.
#   - glslangValidator: GLSL overrides (motion blur).
#   - spirv-val ships with the NDK and needs no download.
# Everything lands in out/host-tools inside the repository.
set -euo pipefail
. "$(dirname "$0")/env.sh"
DEST="$REPO/out/host-tools"
mkdir -p "$DEST"
cd "$DEST"

case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    DXC_URL="https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/dxc_2026_09_29.zip"
    GLSLANG_URL="https://github.com/KhronosGroup/glslang/releases/download/16.6.0/glslang-16.6.0-windows-x86_64-release.zip"
    if [ ! -x dxc/bin/x64/dxc.exe ]; then
      curl -fsSL -o dxc.zip "$DXC_URL"
      # The archive uses backslash separators, which unzip mangles.
      powershell -NoProfile -Command "Expand-Archive -Force dxc.zip dxc"
      rm -f dxc.zip
    fi
    if [ ! -x glslang/bin/glslangValidator.exe ]; then
      curl -fsSL -o glslang.zip "$GLSLANG_URL"
      unzip -q -o glslang.zip -d glslang
      cp glslang/bin/glslang.exe glslang/bin/glslangValidator.exe
      rm -f glslang.zip
    fi
    dxc/bin/x64/dxc.exe --version
    glslang/bin/glslangValidator.exe --version | head -1
    ;;
  *)
    DXC_URL="https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/linux_dxc_2026_09_28.x86_x64.tar.gz"
    if [ ! -x dxc/bin/dxc ]; then
      curl -fsSL -o dxc-linux.tar.gz "$DXC_URL"
      mkdir -p dxc
      tar -xzf dxc-linux.tar.gz -C dxc
      rm -f dxc-linux.tar.gz
    fi
    LD_LIBRARY_PATH="$DEST/dxc/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" dxc/bin/dxc --version
    if command -v glslangValidator >/dev/null 2>&1; then
      glslangValidator --version | head -1
    else
      echo "glslangValidator not found in PATH" >&2
      exit 1
    fi
    if [ -x "$ANDROID_NDK/shader-tools/linux-x86_64/spirv-val" ]; then
      "$ANDROID_NDK/shader-tools/linux-x86_64/spirv-val" --version | head -1
    elif command -v spirv-val >/dev/null 2>&1; then
      spirv-val --version | head -1
    else
      echo "spirv-val not found" >&2
      exit 1
    fi
    ;;
esac
