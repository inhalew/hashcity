#!/bin/bash
# Configure (once), build and stage the native side for the APK:
#   jniLibs/arm64-v8a  libmain.so, librexruntime*.so, librexgpu-*.so,
#                      libSDL3*.so, libc++_shared.so
#   assets/Resources   fonts, button prompts and the RPF key
#
# usage: build_native.sh [jobs]
set -euo pipefail
. "$(dirname "$0")/env.sh"

_cpus="$(nproc)"
_mem_kb="$(awk '/MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null || echo 16000000)"
_mem_gb="$(( _mem_kb / 1024 / 1024 ))"

# Recompiled C++ files (~2 MB each) + ThinLTO backend use ~1.5-2 GiB per active job.
# Cap default parallelism by both CPUs and host RAM so weak PCs do not swap-thrash.
_default_jobs="$_cpus"
if [ "$_mem_gb" -le 8 ]; then
  [ "$_default_jobs" -gt 2 ] && _default_jobs=2
elif [ "$_mem_gb" -le 16 ]; then
  [ "$_default_jobs" -gt 4 ] && _default_jobs=4
else
  [ "$_default_jobs" -gt 2 ] && _default_jobs="$(( _cpus - 2 ))"
fi
JOBS="${1:-$_default_jobs}"
THINLTO_JOBS="${LIBERTY_THINLTO_JOBS:-$_default_jobs}"

[ -d "$ANDROID_NDK" ] || { echo "no NDK at $ANDROID_NDK"; exit 1; }

PYTHON_BIN="python3"
command -v "$PYTHON_BIN" >/dev/null 2>&1 || PYTHON_BIN="python"

"$PYTHON_BIN" "$APP_DIR/scripts/materialize_symlinks.py"
"$APP_DIR/scripts/setup_host_tools.sh"

# Portable baseline for all 64-bit Snapdragon SoCs (Android 10+ / API 29+):
# -march=armv8-a avoids SIGILL on ARMv8.0-A chips (e.g. SD 660/710/835/845),
# while -moutline-atomics dispatches ARMv8.1 LSE atomics at runtime on newer
# Snapdragons (SD 855/865/888/8 Gen 1-3/Elite). HW AES uses runtime HWCAP_AES.
CPU_FLAGS="${LIBERTY_CPU_FLAGS:--march=armv8-a -moutline-atomics -mtune=generic -fno-emulated-tls}"
PGO_MODE="${LIBERTY_ANDROID_PGO:-}"

HOST_TOOL_ARGS=()
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    HOST_TOOL_ARGS+=(
      -DGTA4_NATIVE_SPIRV_VAL="$(winpath "$ANDROID_NDK/shader-tools/windows-x86_64/spirv-val.exe")"
      -DGTA4_NATIVE_GLSLANG_VALIDATOR="$(winpath "$REPO/out/host-tools/glslang/bin/glslangValidator.exe")"
      -DGTA4_NATIVE_DXC_LIBRARY_PATH="$(winpath "$REPO/out/host-tools/dxc/bin/x64")"
    )
    ;;
  *)
    _spirv_val="$ANDROID_NDK/shader-tools/linux-x86_64/spirv-val"
    [ -x "$_spirv_val" ] || _spirv_val="$(command -v spirv-val)"
    _host_zstd=""
    for _z in /usr/lib/x86_64-linux-gnu/libzstd.so.1 /usr/lib/x86_64-linux-gnu/libzstd.so /usr/lib64/libzstd.so.1 /usr/lib/libzstd.so.1; do
      if [ -f "$_z" ]; then
        _host_zstd="$_z"
        break
      fi
    done
    HOST_TOOL_ARGS+=(
      -DGTA4_NATIVE_SPIRV_VAL="$_spirv_val"
      -DGTA4_NATIVE_GLSLANG_VALIDATOR="$(command -v glslangValidator)"
      -DGTA4_NATIVE_DXC="$REPO/out/host-tools/dxc/bin/dxc"
      -DGTA4_NATIVE_DXC_LIBRARY_PATH="$REPO/out/host-tools/dxc/lib"
    )
    [ -n "$_host_zstd" ] && HOST_TOOL_ARGS+=(-DGTA4_TEMPORAL_ZSTD_LIBRARY="$_host_zstd")
    ;;
esac

if [ "${USE_CCACHE:-1}" = "1" ] && command -v ccache >/dev/null 2>&1; then
  export CCACHE_COMPRESS="${CCACHE_COMPRESS:-1}"
  export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-4G}"
  export CCACHE_SLOPPINESS="${CCACHE_SLOPPINESS:-pch_defines,time_macros,include_file_ctime,include_file_mtime}"
  HOST_TOOL_ARGS+=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
  echo "== ccache enabled (max $CCACHE_MAXSIZE)"
fi

_cached_pgo="$(sed -n 's/^LIBERTY_ANDROID_PGO:STRING=//p' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null || true)"
_cached_cxx_flags="$(sed -n 's/^CMAKE_CXX_FLAGS:STRING=//p' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null || true)"
if [ ! -f "$BUILD_DIR/build.ninja" ] || \
   [ "$_cached_cxx_flags" != "$CPU_FLAGS" ] || \
   ! grep -q -- "REXGLUE_BUILD_TOOLS:BOOL=OFF" "$BUILD_DIR/CMakeCache.txt" || \
   ! grep -q -- "REXGLUE_ENABLE_FIDELITYFX:BOOL=OFF" "$BUILD_DIR/CMakeCache.txt" || \
   [ "$_cached_pgo" != "$PGO_MODE" ]; then
  echo "== configuring $BUILD_TYPE in $BUILD_DIR (thinlto-jobs=$THINLTO_JOBS pgo=${PGO_MODE:-off})"
  cmake -S "$REPO" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_C_FLAGS="$CPU_FLAGS" \
    -DCMAKE_CXX_FLAGS="$CPU_FLAGS" \
    -DCMAKE_TOOLCHAIN_FILE="$REPO/toolchains/android.cmake" \
    -DANDROID_NDK="$ANDROID_NDK" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DLIBERTY_RECOMP_TARGET_PLATFORM=android \
    -DLIBERTY_RECOMP_ANDROID_RUNTIME_ASSETS=ON \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DREXGLUE_ENABLE_TRACY=OFF \
    -DREXGLUE_BUILD_TOOLS=OFF \
    -DREXGLUE_BUILD_XENOS_GPU=OFF \
    -DREXGLUE_ENABLE_FIDELITYFX=OFF \
    -DREXGLUE_FIDELITYFX_FRAME_GENERATION=OFF \
    -DLIBERTY_THINLTO_JOBS="$THINLTO_JOBS" \
    -DLIBERTY_ANDROID_PGO="$PGO_MODE" \
    "${HOST_TOOL_ARGS[@]}"
fi

# Calls between unhooked recompiled functions bypass the weak sub_X aliases so
# the compiler can inline them (idempotent; a new codegen loses the rewrite).
DIRECT_CALLS="$REPO/glue/rexglue-sdk-main/gta4-recomp/tools/direct_calls.py"
if [ "${DIRECT_CALLS_ENABLE:-1}" = "1" ]; then
  "$PYTHON_BIN" "$(winpath "$DIRECT_CALLS")" apply
else
  "$PYTHON_BIN" "$(winpath "$DIRECT_CALLS")" undo
fi
echo "== building with $JOBS jobs (thinlto-jobs=$THINLTO_JOBS)"
# Every behaviour-changing cvar must be in the hack registry (safe mode).
if [ -f "$REPO/glue/rexglue-sdk-main/gta4-recomp/tools/check_hack_registry.py" ]; then
  "$PYTHON_BIN" "$REPO/glue/rexglue-sdk-main/gta4-recomp/tools/check_hack_registry.py" || { echo "!! hack registry check failed"; exit 1; }
fi
cmake --build "$BUILD_DIR" --target LibertyRecomp -- -j"$JOBS" || { echo "!! native build failed"; exit 1; }

echo "== staging libraries"
mkdir -p "$JNILIBS"
# Only the engine's libraries; the driver proxy's come from build_driver_proxy.sh.
rm -f "$JNILIBS"/libmain.so "$JNILIBS"/libliberty_install.so "$JNILIBS"/librexruntime.so "$JNILIBS"/librexgpu-*.so "$JNILIBS"/libamd_fidelityfx_*.so "$JNILIBS"/libSDL3.so "$JNILIBS"/libc++_shared.so
for so in "$BUILD_DIR"/glue/gta4-recomp/libmain.so \
          "$BUILD_DIR"/glue/gta4-recomp/libliberty_install.so "$REX_OUT_DIR"/librexruntime.so \
          "$REX_OUT_DIR"/librexgpu-*.so "$REX_OUT_DIR"/libSDL3.so; do
  [ -f "$so" ] || continue
  # Packaged unstripped by default so ndk-stack and simpleperf can resolve
  # frames. STRIP=1 makes a smaller APK.
  if [ "${STRIP:-0}" = "1" ]; then
    "$NDK_BIN/llvm-strip" --strip-unneeded -o "$JNILIBS/$(basename "$so")" "$so"
  else
    cp "$so" "$JNILIBS/"
  fi
done
cp "$NDK_SYSROOT_LIB/libc++_shared.so" "$JNILIBS/"

echo "== checks"
# A hook added after the hooked list was taken must not be bypassed.
NM_OUT="$(mktemp)"
"$NDK_BIN/llvm-nm" --defined-only "$BUILD_DIR/glue/gta4-recomp/libmain.so" > "$NM_OUT"
"$PYTHON_BIN" "$(winpath "$DIRECT_CALLS")" check "$(winpath "$NM_OUT")" || {
  echo "!! run: direct_calls.py hooks <llvm-nm libmain.so> && direct_calls.py apply, then rebuild"; exit 1; }
rm -f "$NM_OUT"
"$NDK_BIN/llvm-nm" -D --defined-only "$JNILIBS/libmain.so" | grep -E ' SDL_main$' >/dev/null || {
  echo "!! SDL_main is not exported from libmain.so"; exit 1; }
# Every DT_NEEDED entry must be either staged here or a system library.
for so in "$JNILIBS"/*.so; do
  for need in $("$NDK_BIN/llvm-readelf" -d "$so" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p'); do
    case "$need" in
      libc.so|libm.so|libdl.so|liblog.so|libandroid.so|libvulkan.so|libEGL.so|libGLESv2.so|libGLESv3.so|libOpenSLES.so|libaaudio.so|libz.so|libmediandk.so|libnativewindow.so|libjnigraphics.so) ;;
      *) [ -f "$JNILIBS/$need" ] || { echo "!! $(basename "$so") needs $need, which is not staged"; exit 1; } ;;
    esac
  done
done
ls -la "$JNILIBS"

echo "== staging resources"
RES="$ASSETS/Resources"
rm -rf "$RES"
mkdir -p "$RES/button_prompts"
cp -r "$REPO/LibertyRecompLib/font_atlases" "$RES/"
cp -r "$REPO/LibertyRecompLib/private/button_prompts/." "$RES/button_prompts/"
[ -f "$REPO/LibertyRecompLib/aes_key.bin" ] && cp "$REPO/LibertyRecompLib/aes_key.bin" "$RES/"
[ -f "$REPO/os/android/seed_recipes.bin" ] && cp "$REPO/os/android/seed_recipes.bin" "$RES/seed_recipes.bin"
du -sh "$RES"
echo "== done"
