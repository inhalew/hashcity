# Android NDK CMake Toolchain wrapper
# Requirements:
#   - Android SDK >= 34        (set ANDROID_HOME or ANDROID_SDK_ROOT)
#   - NDK r26b (26.1.10909125) (set ANDROID_NDK or let SDK manager install it)
#   - Java 17+                 (for Gradle)
#
# Usage:
#   cmake -DCMAKE_TOOLCHAIN_FILE=toolchains/android.cmake \
#         -DANDROID_ABI=arm64-v8a \
#         -DANDROID_PLATFORM=android-26 \
#         -DLIBERTY_RECOMP_TARGET_PLATFORM=android \
#         -DLIBERTY_RECOMP_EMBEDDED_GAME_PATH=tools/local_game_payload \
#         ..
#
# Or use Gradle (recommended for packaging):
#   cd android/ && ./gradlew assembleRelease

# Resolve NDK path
if(NOT DEFINED ANDROID_NDK)
    if(DEFINED ENV{ANDROID_NDK})
        set(ANDROID_NDK "$ENV{ANDROID_NDK}")
    elseif(DEFINED ENV{ANDROID_HOME})
        file(GLOB _ndk_dirs "$ENV{ANDROID_HOME}/ndk/*")
        if(_ndk_dirs)
            list(SORT _ndk_dirs ORDER DESCENDING)
            list(GET _ndk_dirs 0 ANDROID_NDK)
        endif()
    elseif(DEFINED ENV{ANDROID_SDK_ROOT})
        file(GLOB _ndk_dirs "$ENV{ANDROID_SDK_ROOT}/ndk/*")
        if(_ndk_dirs)
            list(SORT _ndk_dirs ORDER DESCENDING)
            list(GET _ndk_dirs 0 ANDROID_NDK)
        endif()
    endif()
endif()

if(NOT EXISTS "${ANDROID_NDK}")
    message(FATAL_ERROR
        "Android NDK not found. Set ANDROID_NDK, ANDROID_HOME, or ANDROID_SDK_ROOT.")
endif()

# Defaults MUST be set before chain-loading android.toolchain.cmake.
if(NOT DEFINED ANDROID_ABI)
    set(ANDROID_ABI "arm64-v8a")
endif()
if(NOT DEFINED ANDROID_PLATFORM)
    set(ANDROID_PLATFORM "android-29")
endif()
if(NOT DEFINED ANDROID_STL)
    # Multiple C++ shared libraries (libmain, librexruntime, librexgpu-*,
    # libliberty_install) require a single shared libc++_shared.so.
    set(ANDROID_STL "c++_shared")
endif()

message(STATUS "Using Android NDK: ${ANDROID_NDK}")

# Chain-load the real NDK toolchain
include("${ANDROID_NDK}/build/cmake/android.toolchain.cmake")
