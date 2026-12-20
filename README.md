<p align="center">
  <img src="docs/android/images/xbox360_logo.png" alt="Xbox 360" width="260" />
</p>

# HashCity

Native Android port of the Xbox 360 static recompilation of Grand Theft Auto IV, based on [Liberty Recompiled](https://github.com/OZORDI/LibertyRecomp), [Liberty Recompiled Android](https://github.com/vaduur/LibertyRecompAndroid) and ReXGlue.

The game code is statically recompiled to native `arm64-v8a` and renders through Vulkan (bundled Mesa Turnip for Adreno 6xx/7xx, or system/custom Vulkan driver). No emulator or JIT is used.

**No game files are included.** You need your own legally obtained Xbox 360 copy of GTA IV and Title Update 8.

## Requirements

| Component | Requirement |
| --- | --- |
| SoC | 64-bit Qualcomm Snapdragon (`arm64-v8a`, `ARMv8.0-A` baseline with runtime LSE atomics and runtime `HWCAP_AES`) |
| GPU | Adreno 6xx / 7xx (bundled Turnip 26.3.0-R6) or Adreno 8xx (system or custom `.zip` driver). Vulkan 1.2 required. |
| OS | Android 10 (API 29) or newer, 16 KB page-size compatible |
| RAM | 8 GB recommended |
| Storage | ~7 GB installed (~15 GB free during installation from `.iso`) |
| Input | XInput gamepad (USB/Bluetooth) or built-in on-screen gamepad |

## Tests on Samsung Galaxy S24

Device: **Samsung Galaxy S24 (`SM-S921E`)** — Snapdragon 8 Gen 3 (`SM8650`), Adreno 750v2, 8 GB RAM, 120 Hz.

<p align="center">
  <img src="docs/android/images/s24_live.png" alt="HashCity running on Samsung Galaxy S24" width="760" />
</p>

Measured in live gameplay (Hove Beach, 30 FPS cap, SMAA + CAS, Turnip R6 `sysmem`, PGO + ThinLTO build):

| Metric | Earlier build (Wave 2) | Current build (Wave 3) |
| --- | --- | --- |
| Spinlock contention (`yields/spins-5s`) | `0 / 43258`, `0 / 9268` | `0 / 1039–5057`, `0 / 465–2732` |
| Pipeline sync waits (120-frame window) | — | `0` (`0.0 ms/f`), handoff wait `14.1–26.9 ms/f` |
| GPU thermal level / clock | level 13 (`231 MHz`) | level 6 (`680 MHz`) -> 11 (`366 MHz`) -> 12 (`310 MHz`) |
| Thermal headroom / battery / GPU temp | `0.92` / `41.9 °C` / `59.3 °C` | `0.80–0.87` / `39.2 °C` / `55.4–62.4 °C` |
| Thermal guard | off | active (`dd-factor 0.90–1.00`) |
| Memory (`TOTAL PSS` / `SWAP PSS`) | swap `351.3 MB` | `2383 MB` PSS / `190.6 MB` swap |

Verified native ARM64/NEON hot-path hooks on device (`logcat`):
`sub_8284E060` (`atStringHash`), `sub_8286AF60` (ARMv8 HW AES), `sub_828774D8` (`inflate_fast`), `sub_821F4490` (`CFont::GetStringWidth`), `sub_822CC090` (zone blender), `sub_82443D40` (anim weight blender), `sub_8233CBF0` (NEON slot table).

## Installation

1. Install `hashcity-release.apk` (`com.hashcity`).
2. Open **HashCity** and grant All Files Access when prompted.
3. Choose your Xbox 360 `.iso` and Title Update 8 in the launcher (optional: TLAD / TBOGT) and tap **Install**.
4. Tap **Play**. On first launch the app precompiles shaders and pipelines automatically.

If you already have installed game files and saves in `/sdcard/gtaiv/LibertyRecomp/game`, HashCity detects and uses them automatically without copying. Fresh installs go into `/sdcard/gtaiv/HashCity/game`.

## Building from source

Requires Linux/WSL, Android NDK (r29+), Android SDK (API 35/36), JDK 17/21, CMake, Ninja, Python 3.

```bash
# 1. Build Vulkan driver proxy + libadrenotools
bash os/android/scripts/build_driver_proxy.sh

# 2. Build native libraries (portable ARMv8-A + outline-atomics + optional PGO)
LIBERTY_ANDROID_PGO=out/android-pgo.profdata bash os/android/scripts/build_native.sh

# 3. Package release APK -> os/android/app/build/outputs/apk/release/hashcity-release.apk
bash os/android/scripts/build_apk.sh release
```

To install via ADB:

```bash
bash os/android/scripts/install.sh release
```

## Credits

- [Liberty Recompiled](https://github.com/OZORDI/LibertyRecomp) & ReXGlue
- [vaduur/LibertyRecompAndroid](https://github.com/vaduur/LibertyRecompAndroid) (initial Android port)
- Mesa Turnip & libadrenotools
- Claude (Originally by LibertyRecompAndroid)
- Gemini Neon

## Links

- News & updates: [t.me/grnring](https://t.me/grnring)
