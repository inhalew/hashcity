package com.hashcity;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInfo;
import android.content.res.AssetManager;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Build;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/**
 * Hosts the Graine RexGlue runtime.
 *
 * <p>SDL owns the window, the event loop and the native thread. Before SDL
 * loads libmain.so this class only prepares what the runtime reads from the
 * environment:</p>
 * <ul>
 *   <li>{@code XDG_DATA_HOME} - the app's external files directory. The title
 *       keeps everything under {@code LibertyRecomp/} there, so the game is
 *       pushed to {@code /sdcard/Android/data/com.libertyrecomp/files/LibertyRecomp/game}
 *       without any storage permission.</li>
 *   <li>{@code REX_RESOURCES_DIR} - fonts, button prompts and the RPF key,
 *       copied out of the APK on the first launch of each install.</li>
 *   <li>{@code args.txt} next to {@code LibertyRecomp/} - one cvar per line,
 *       passed to SDL_main, so settings change without a rebuild.</li>
 *   <li>{@code driver.txt} beside it - "system" to bypass the bundled Turnip
 *       Vulkan driver.</li>
 * </ul>
 */
public class HashCityActivity extends SDLActivity {

    private static final String TAG = "HashCity";
    private static final String RESOURCES = "Resources";
    private static final String RESOURCES_STAMP = ".stamp";
    private static final String DEFAULT_ARGS = "default_args.txt";

    private String[] mArguments = new String[0];
    /** "--android_surface=WxH" in args.txt: fixed swapchain size, scaled to the panel by the display hardware. */
    private static final String SURFACE_ARGUMENT = "--android_surface=";
    private String mDriverMode = DriverBridge.TURNIP;
    /** driver.txt as found, for the launch report. */
    private String mDriverText;
    private File mDataRoot;
    private static final String LAUNCH_REPORT = "last_launch.txt";
    /** Intent extra from the launcher's "Play (Debug Log)". */
    static final String EXTRA_DEBUG_LOG = "debug_log";
    /** Launcher "Performance & FPS settings": no sun shadow map. */
    static final String EXTRA_SHADOWS_OFF = "perf_shadows_off";
    /** Launcher "Performance & FPS settings": fixed 0.5 draw distance. */
    static final String EXTRA_HALF_DRAW_DISTANCE = "perf_half_draw_distance";
    /** Launcher "Performance & FPS settings": GPU held at its highest clock. */
    static final String EXTRA_GPU_TURBO = "perf_gpu_turbo";
    /** Launcher "Performance & FPS settings": Android's sustained performance mode. */
    static final String EXTRA_SUSTAINED = "perf_sustained";
    /** Launcher "Performance & FPS settings": draw distance follows thermal headroom. */
    static final String EXTRA_THERMAL_GUARD = "perf_thermal_guard";
    /** Launcher "Performance & FPS settings": the port's shortcuts off (gta4_hack_registry.h). */
    static final String EXTRA_SAFE_MODE = "perf_safe_mode";
    /** Launcher "Performance & FPS settings": reflection intervals in frames. */
    static final String EXTRA_WATER_REFLECTION_INTERVAL = "perf_water_reflection_interval";
    static final String EXTRA_OTHER_REFLECTION_INTERVAL = "perf_other_reflection_interval";
    /** Launcher "Performance & FPS settings": -1 = Auto (in-game / GPU default), 0/30/40/60 = override. */
    static final String EXTRA_FPS_TARGET = "perf_fps_target";
    /** Launcher "Performance & FPS settings": "auto", "gmem", or "sysmem". */
    static final String EXTRA_TURNIP_MODE = "perf_turnip_mode";
    /** Launcher "Performance & FPS settings": pin hottest threads to big/prime cores. */
    static final String EXTRA_PIN_HOT_THREADS = "perf_pin_hot_threads";
    /** Launcher "Performance & FPS settings": "auto" or "WxH" fixed render surface. */
    static final String EXTRA_SURFACE_RES = "perf_surface_res";
    /** Launcher "Performance & FPS settings": 60 FPS gameplay, physics, camera and UI fixes. */
    static final String EXTRA_HIGH_FPS_FIXES = "perf_high_fps_fixes";
    /** Launcher "Performance & FPS settings": automatic reflection FPS guard. */
    static final String EXTRA_FPS_GUARD = "perf_fps_guard";
    /** Launcher "Performance & FPS settings": traffic/ped density scale (-1 = default). */
    static final String EXTRA_DENSITY_SCALE = "perf_density_scale";
    /** Launcher "Graphics & Input settings". */
    static final String EXTRA_STRETCH_FULLSCREEN = "gfx_stretch_fullscreen";
    static final String EXTRA_AA_MODE = "gfx_aa_mode";
    static final String EXTRA_ANISO = "gfx_aniso";
    static final String EXTRA_UPSCALER = "gfx_upscaler";
    static final String EXTRA_DISABLE_DOF = "gfx_disable_dof";
    static final String EXTRA_MOTION_BLUR = "gfx_motion_blur";
    static final String EXTRA_MODERN_SHADERS = "gfx_modern_shaders";
    static final String EXTRA_SHADOW_SIZE = "gfx_shadow_size";
    static final String EXTRA_REFLECTION_RES = "gfx_reflection_res";
    static final String EXTRA_DRAW_DIST = "gfx_draw_dist";
    static final String EXTRA_TOUCH_CONTROLS = "ctrl_touch_controls";
    static final String EXTRA_SONY_ENABLED = "ctrl_sony_enabled";
    static final String EXTRA_BENCHMARK_LOG = "perf_benchmark_log";
    static final String EXTRA_FAST_STREAMING = "perf_fast_streaming";
    private int mFpsTarget = -1;
    private boolean mDebugLog;
    private File mDebugLogFile;
    private AudioManager mAudioManager;
    private AudioDeviceCallback mAudioDeviceCallback;
    private BroadcastReceiver mVolumeReceiver;
    private int mLastAudioMuted = -1;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        prepareEnvironment();
        super.onCreate(savedInstanceState);
        // A controller-driven game sends no touch events for minutes at a time.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 35 && mFpsTarget != 0) {
            getWindow().setFrameRateBoostOnTouchEnabled(false);
        }
        registerAudioDeviceMonitor();
        // Steady clocks the device can hold, instead of peaks followed by
        // throttling (only where the device supports it).
        Intent intent = getIntent();
        if (intent != null && intent.getBooleanExtra(EXTRA_SUSTAINED, false)) {
            android.os.PowerManager power = (android.os.PowerManager) getSystemService(POWER_SERVICE);
            boolean supported = power != null && power.isSustainedPerformanceModeSupported();
            if (supported) getWindow().setSustainedPerformanceMode(true);
            Log.w(TAG, "sustained performance mode: "
                    + (supported ? "on" : "not supported by this device"));
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        syncAudioMutedState();
    }

    @Override
    protected void onPause() {
        try {
            nativeFlushBenchmarkReport();
        } catch (Throwable ignored) {
        }
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        try {
            nativeFlushBenchmarkReport();
        } catch (Throwable ignored) {
        }
        if (mVolumeReceiver != null) {
            try {
                unregisterReceiver(mVolumeReceiver);
            } catch (Throwable ignored) {
            }
            mVolumeReceiver = null;
        }
        if (mAudioManager != null && mAudioDeviceCallback != null) {
            try {
                mAudioManager.unregisterAudioDeviceCallback(mAudioDeviceCallback);
            } catch (Throwable ignored) {
            }
            mAudioDeviceCallback = null;
        }
        super.onDestroy();
    }

    private static native void nativeTrimArchiveCache(int level);
    private static native void nativeFlushBenchmarkReport();
    private static native void nativeSetAudioMuted(boolean muted);

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (level >= TRIM_MEMORY_RUNNING_MODERATE) {
            Log.w(TAG, "onTrimMemory level=" + level);
            try {
                nativeTrimArchiveCache(level);
            } catch (Throwable ignored) {
            }
        }
    }

    private void syncAudioMutedState() {
        try {
            AudioManager am = mAudioManager != null
                    ? mAudioManager : (AudioManager) getSystemService(AUDIO_SERVICE);
            if (am == null) return;
            boolean muted = am.getStreamVolume(AudioManager.STREAM_MUSIC) == 0
                    || am.isStreamMute(AudioManager.STREAM_MUSIC);
            int state = muted ? 1 : 0;
            if (state == mLastAudioMuted) return;
            nativeSetAudioMuted(muted);
            mLastAudioMuted = state;
        } catch (UnsatisfiedLinkError ignored) {
        } catch (Throwable ignored) {
        }
    }

    private boolean isBluetoothAudioSinkActive() {
        try {
            AudioManager am = mAudioManager != null
                    ? mAudioManager : (AudioManager) getSystemService(AUDIO_SERVICE);
            if (am == null) return false;
            for (AudioDeviceInfo dev : am.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
                int type = dev.getType();
                if (type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
                        || type == AudioDeviceInfo.TYPE_BLE_HEADSET
                        || type == AudioDeviceInfo.TYPE_BLE_SPEAKER) {
                    return true;
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    static File resolveInternalShaderCacheDir(Context context) {
        File dir = new File(context.getFilesDir(), "shader_cache");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return dir;
    }

    static void migrateLegacyShaderCache(File dataRoot, File internalCacheDir) {
        File stamp = new File(internalCacheDir, ".migrated_v1");
        if (stamp.isFile()) return;
        boolean ok = true;
        File legacyNative = new File(resolveAppDir(dataRoot), "shader_cache/gta4-native");
        if (legacyNative.isDirectory()) {
            ok = copyCacheTree(legacyNative, new File(internalCacheDir, "gta4-native"));
        }
        if (ok) {
            try (OutputStream out = new FileOutputStream(stamp)) {
                out.write('1');
            } catch (IOException e) {
                Log.w(TAG, "could not write shader cache migration stamp", e);
            }
        }
    }

    private static boolean copyCacheTree(File srcDir, File dstDir) {
        File[] children = srcDir.listFiles();
        if (children == null) return true;
        //noinspection ResultOfMethodCallIgnored
        dstDir.mkdirs();
        boolean allOk = true;
        byte[] buf = new byte[64 * 1024];
        for (File child : children) {
            File target = new File(dstDir, child.getName());
            if (child.isDirectory()) {
                if (!copyCacheTree(child, target)) allOk = false;
            } else if (child.isFile() && !target.exists()) {
                try (InputStream in = new FileInputStream(child);
                     OutputStream out = new FileOutputStream(target)) {
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                } catch (IOException e) {
                    Log.w(TAG, "migrating " + child + " failed", e);
                    allOk = false;
                }
            }
        }
        return allOk;
    }

    private void registerAudioDeviceMonitor() {
        try {
            mAudioManager = (AudioManager) getSystemService(AUDIO_SERVICE);
            if (mAudioManager == null) return;
            mAudioDeviceCallback = new AudioDeviceCallback() {
                @Override
                public void onAudioDevicesAdded(AudioDeviceInfo[] addedDevices) {
                    logAudioRouteChange("added", addedDevices);
                }

                @Override
                public void onAudioDevicesRemoved(AudioDeviceInfo[] removedDevices) {
                    logAudioRouteChange("removed", removedDevices);
                }

                private void logAudioRouteChange(String action, AudioDeviceInfo[] devices) {
                    if (devices == null) return;
                    for (AudioDeviceInfo dev : devices) {
                        if (!dev.isSink()) continue;
                        int type = dev.getType();
                        if (type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
                                || type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO
                                || type == AudioDeviceInfo.TYPE_BLE_HEADSET
                                || type == AudioDeviceInfo.TYPE_BLE_SPEAKER
                                || type == AudioDeviceInfo.TYPE_USB_HEADSET
                                || type == AudioDeviceInfo.TYPE_USB_DEVICE
                                || type == AudioDeviceInfo.TYPE_WIRED_HEADSET
                                || type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES) {
                            Log.i(TAG, "audio output " + action + ": " + dev.getProductName()
                                    + " type=" + type);
                        }
                    }
                }
            };
            mAudioManager.registerAudioDeviceCallback(mAudioDeviceCallback, null);

            mVolumeReceiver = new BroadcastReceiver() {
                @Override
                public void onReceive(Context context, Intent intent) {
                    syncAudioMutedState();
                }
            };
            IntentFilter filter = new IntentFilter();
            filter.addAction("android.media.VOLUME_CHANGED_ACTION");
            filter.addAction(AudioManager.ACTION_AUDIO_BECOMING_NOISY);
            if (Build.VERSION.SDK_INT >= 33) {
                registerReceiver(mVolumeReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
            } else {
                registerReceiver(mVolumeReceiver, filter);
            }
            syncAudioMutedState();
        } catch (Throwable t) {
            Log.w(TAG, "audio device callback unavailable", t);
        }
    }

    /**
     * Picks the Vulkan driver before SDL loads libmain.so; see DriverBridge.
     * When no driver can run the game, the error thrown here is shown by
     * SDLActivity in a dialog instead of the game closing without a word.
     */
    @Override
    public void loadLibraries() {
        String status = DriverBridge.initialize(this, mDriverMode);
        String reason = DriverBridge.unusableReason(status);
        writeLaunchReport(status, reason);
        if (reason != null) {
            throw new UnsatisfiedLinkError(reason
                    + "\n\nSupported GPUs: Qualcomm Adreno 6xx/7xx/8xx, ARM Mali (experimental)."
                    + "\nA report was saved to " + new File(mDataRoot, LAUNCH_REPORT).getAbsolutePath() + ".");
        }
        super.loadLibraries();
        syncAudioMutedState();
    }

    /**
     * Device, GPU and driver facts of this launch in the data folder, so a
     * player without adb can attach them to a bug report.
     */
    @SuppressWarnings("deprecation")
    private void writeLaunchReport(String driverStatus, String problem) {
        if (mDataRoot == null) return;
        StringBuilder report = new StringBuilder();
        String version = "?";
        try {
            PackageInfo info = getPackageManager().getPackageInfo(getPackageName(), 0);
            version = info.versionName + " (" + info.versionCode + ")";
        } catch (Exception ignored) {
        }
        report.append("HashCity for Android ").append(version).append('\n');
        report.append("time: ").append(new java.util.Date()).append('\n');
        report.append("device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(" (").append(Build.DEVICE).append(", board ").append(Build.BOARD)
                .append(", hardware ").append(Build.HARDWARE).append(")\n");
        if (Build.VERSION.SDK_INT >= 31) {
            report.append("soc: ").append(Build.SOC_MANUFACTURER).append(' ')
                    .append(Build.SOC_MODEL).append('\n');
        }
        report.append("android: ").append(Build.VERSION.RELEASE).append(" (API ")
                .append(Build.VERSION.SDK_INT).append(")\n");
        report.append("abis: ").append(String.join(", ", Build.SUPPORTED_ABIS)).append('\n');
        try {
            report.append("page size: ")
                    .append(Os.sysconf(android.system.OsConstants._SC_PAGESIZE)).append('\n');
        } catch (Exception ignored) {
        }
        String kgsl = readFirstLine(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
        report.append("kgsl gpu: ").append(kgsl != null ? kgsl : "(not readable or not Adreno)")
                .append('\n');
        report.append("driver.txt: ")
                .append(mDriverText == null ? "(none)" : "\"" + mDriverText + "\"")
                .append(" -> ").append(mDriverMode).append('\n');
        report.append("driver status: ").append(driverStatus).append('\n');
        if (mDebugLog) {
            report.append("debug log: ")
                    .append(mDebugLogFile != null ? mDebugLogFile.getAbsolutePath() : "could not start")
                    .append('\n');
        }
        report.append("result: ").append(problem == null ? "driver usable, starting the game"
                : "cannot start: " + problem.replace('\n', ' ')).append('\n');
        try (OutputStream out = new FileOutputStream(new File(mDataRoot, LAUNCH_REPORT))) {
            out.write(report.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "writing the launch report failed", e);
        }
        Log.i(TAG, "launch report:\n" + report);
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        // Skip SDLSurface's unused ScaleGestureDetector on finger touches to eliminate per-touch
        // Java object allocations and periodic ART GC pauses during camera/stick gestures.
        SDLSurface surface = new SDLSurface(context) {
            @Override
            public boolean onTouch(View v, MotionEvent event) {
                final int pointerCount = event.getPointerCount();
                final int action = event.getActionMasked();
                int idx = (action == MotionEvent.ACTION_POINTER_UP
                        || action == MotionEvent.ACTION_POINTER_DOWN)
                        ? event.getActionIndex() : 0;
                for (int p = idx; p < pointerCount; ++p) {
                    int tool = event.getToolType(p);
                    if (tool != MotionEvent.TOOL_TYPE_FINGER
                            && tool != MotionEvent.TOOL_TYPE_UNKNOWN) {
                        return super.onTouch(v, event);
                    }
                    if (idx != 0) break;
                }
                final int touchDevId = event.getDeviceId();
                final float invW = mWidth > 1.0f ? (1.0f / (mWidth - 1.0f)) : 0.0f;
                final float invH = mHeight > 1.0f ? (1.0f / (mHeight - 1.0f)) : 0.0f;
                int i = idx;
                do {
                    int pointerId = event.getPointerId(i);
                    float nx = mWidth <= 1.0f ? 0.5f : (event.getX(i) * invW);
                    float ny = mHeight <= 1.0f ? 0.5f : (event.getY(i) * invH);
                    float pressure = event.getPressure(i);
                    if (pressure > 1.0f) pressure = 1.0f;
                    SDLActivity.onNativeTouch(touchDevId, pointerId, action, nx, ny, pressure);
                    if (action == MotionEvent.ACTION_POINTER_UP
                            || action == MotionEvent.ACTION_POINTER_DOWN) {
                        break;
                    }
                } while (++i < pointerCount);
                return true;
            }
        };
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            surface.getHolder().addCallback(new android.view.SurfaceHolder.Callback() {
                @Override
                public void surfaceCreated(android.view.SurfaceHolder holder) {
                    applySurfaceFrameRate(holder);
                }
                @Override
                public void surfaceChanged(android.view.SurfaceHolder holder, int format, int w, int h) {
                    applySurfaceFrameRate(holder);
                }
                @Override
                public void surfaceDestroyed(android.view.SurfaceHolder holder) {}
            });
        }
        return surface;
    }

    private void applySurfaceFrameRate(android.view.SurfaceHolder holder) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return;
        try {
            float targetHz = 60.0f;
            int compat = android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE;
            if (mFpsTarget == 0) {
                android.view.Display display = getDisplay();
                float peakHz = 60.0f;
                if (display != null) {
                    for (android.view.Display.Mode mode : display.getSupportedModes()) {
                        if (mode.getRefreshRate() > peakHz) peakHz = mode.getRefreshRate();
                    }
                }
                targetHz = peakHz;
                compat = android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT;
            } else if (mFpsTarget == 40) {
                targetHz = 40.0f;
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                int changeStrategy = (mFpsTarget == 0)
                        ? android.view.Surface.CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS
                        : android.view.Surface.CHANGE_FRAME_RATE_ALWAYS;
                holder.getSurface().setFrameRate(targetHz, compat, changeStrategy);
            } else {
                // Hint exact cadence so LTPO panels lock cleanly.
                holder.getSurface().setFrameRate(targetHz, compat);
            }
        } catch (Throwable ignored) {
        }
    }

    @Override
    protected String[] getArguments() {
        return mArguments;
    }

    /**
     * SDL re-requests the orientation when it creates its window. It reads the
     * SDL_ORIENTATIONS hint from application-level SDL_ENV.* metadata only, so
     * the manifest's activity-level entry never reached it: with no hint and a
     * resizable window it asked for FULL_USER, and phones held upright turned
     * the game to portrait (seen on a moto edge 30 fusion and a Samsung).
     * The game is landscape only, in either direction.
     */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        super.setOrientationBis(w, h, resizable, "LandscapeLeft LandscapeRight");
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
        }
    }

    // The launcher's performance test settings replace these cvars' lines in
    // args.txt for this run (the file itself is left as it is).
    private void applyPerformanceTestArguments(List<String> arguments) {
        Intent intent = getIntent();
        if (intent == null || !intent.hasExtra(EXTRA_SHADOWS_OFF)) return;
        boolean shadowsOff = intent.getBooleanExtra(EXTRA_SHADOWS_OFF, false);
        // 0 = off.
        int water = Math.max(0, Math.min(intent.getIntExtra(EXTRA_WATER_REFLECTION_INTERVAL, 1), 3));
        int environment =
                Math.max(0, Math.min(intent.getIntExtra(EXTRA_OTHER_REFLECTION_INTERVAL, 1), 3));
        arguments.removeIf(a -> a.startsWith("--gta4_native_shadow_interval")
                || a.startsWith("--gta4_native_water_reflection_interval")
                || a.startsWith("--gta4_native_environment_reflection_interval"));
        arguments.add("--gta4_native_shadow_interval=" + (shadowsOff ? 0 : 1));
        arguments.removeIf(a -> a.startsWith("--android_gpu_turbo"));
        arguments.add("--android_gpu_turbo=" + intent.getBooleanExtra(EXTRA_GPU_TURBO, false));
        if (intent.hasExtra(EXTRA_PIN_HOT_THREADS)) {
            arguments.removeIf(a -> a.startsWith("--android_pin_hot_threads"));
            arguments.add("--android_pin_hot_threads="
                    + intent.getBooleanExtra(EXTRA_PIN_HOT_THREADS, true));
        }
        mFpsTarget = intent.getIntExtra(EXTRA_FPS_TARGET, -1);
        if (mFpsTarget >= 0) {
            arguments.removeIf(a -> a.startsWith("--gta4_frame_limit"));
            arguments.add("--gta4_frame_limit=" + mFpsTarget);
        }
        if (intent.hasExtra(EXTRA_HIGH_FPS_FIXES)) {
            arguments.removeIf(a -> a.startsWith("--gta4_high_fps_fixes"));
            arguments.add("--gta4_high_fps_fixes="
                    + intent.getBooleanExtra(EXTRA_HIGH_FPS_FIXES, true));
        }
        if (intent.hasExtra(EXTRA_FPS_GUARD)) {
            arguments.removeIf(a -> a.startsWith("--gta4_fps_guard"));
            arguments.add("--gta4_fps_guard="
                    + (intent.getBooleanExtra(EXTRA_FPS_GUARD, false) ? "1" : "0"));
        }
        String surfaceRes = intent.getStringExtra(EXTRA_SURFACE_RES);
        boolean stretch = intent.getBooleanExtra(EXTRA_STRETCH_FULLSCREEN, true);
        if (surfaceRes != null && !surfaceRes.isEmpty()) {
            arguments.removeIf(a -> a.startsWith(SURFACE_ARGUMENT)
                    || a.startsWith("--resolution")
                    || a.startsWith("--gta4_output_height_cap")
                    || a.startsWith("--video_mode_width")
                    || a.startsWith("--video_mode_height"));
            switch (surfaceRes) {
                case "auto":
                case "720p":
                    arguments.add("--resolution=720p");
                    arguments.add("--gta4_output_height_cap=0");
                    break;
                case "540p":
                    arguments.add("--resolution=540p");
                    arguments.add("--gta4_output_height_cap=0");
                    break;
                case "720p_full":
                case "1280x720":
                    arguments.add("--resolution=auto");
                    arguments.add("--gta4_output_height_cap=720");
                    break;
                case "900p":
                case "1600x900":
                    arguments.add("--resolution=auto");
                    arguments.add("--gta4_output_height_cap=900");
                    break;
                case "1080p":
                case "1920x1080":
                    arguments.add("--resolution=auto");
                    arguments.add("--gta4_output_height_cap=0");
                    break;
                default:
                    if (surfaceRes.contains("x")) {
                        String[] dims = surfaceRes.split("x");
                        if (dims.length == 2) {
                            arguments.add("--video_mode_width=" + dims[0].trim());
                            arguments.add("--video_mode_height=" + dims[1].trim());
                        }
                    }
                    break;
            }
        }
        if (stretch) {
            arguments.removeIf(a -> a.startsWith("--present_letterbox")
                    || a.startsWith("--gta4_aspect_ratio"));
            arguments.add("--present_letterbox=false");
            arguments.add("--gta4_aspect_ratio=auto");
        }
        if (intent.hasExtra(EXTRA_AA_MODE)) {
            String aa = intent.getStringExtra(EXTRA_AA_MODE);
            if (aa != null && !aa.isEmpty()) {
                arguments.removeIf(a -> a.startsWith("--gta4_native_anti_aliasing"));
                arguments.add("--gta4_native_anti_aliasing=" + aa);
                arguments.add("--gta4_native_anti_aliasing_unified=true");
            }
        }
        if (intent.hasExtra(EXTRA_ANISO)) {
            String aniso = intent.getStringExtra(EXTRA_ANISO);
            if (aniso != null && !aniso.isEmpty()) {
                arguments.removeIf(a -> a.startsWith("--gta4_anisotropic_filtering"));
                arguments.add("--gta4_anisotropic_filtering=" + aniso);
            }
        }
        if (intent.hasExtra(EXTRA_UPSCALER)) {
            String up = intent.getStringExtra(EXTRA_UPSCALER);
            arguments.removeIf(a -> a.startsWith("--gta4_native_upscaler")
                    || a.startsWith("--gta4_fsr1_quality")
                    || a.startsWith("--gta4_fsr1_sharpness_reduction")
                    || a.startsWith("--gta4_temporal_upscaler_quality")
                    || a.startsWith("--gta4_cas_sharpness"));
            if ("cas".equals(up) || (up != null && up.startsWith("fsr3"))) {
                arguments.add("--gta4_native_upscaler=cas");
                arguments.add("--gta4_cas_sharpness=0.45");
            } else if ("fsr1_uq".equals(up)) {
                arguments.add("--gta4_native_upscaler=fsr1");
                arguments.add("--gta4_fsr1_quality=ultra_quality");
                arguments.add("--gta4_fsr1_sharpness_reduction=0.15");
            } else if ("fsr1_q".equals(up)) {
                arguments.add("--gta4_native_upscaler=fsr1");
                arguments.add("--gta4_fsr1_quality=quality");
                arguments.add("--gta4_fsr1_sharpness_reduction=0.15");
            } else if ("fsr1_b".equals(up)) {
                arguments.add("--gta4_native_upscaler=fsr1");
                arguments.add("--gta4_fsr1_quality=balanced");
                arguments.add("--gta4_fsr1_sharpness_reduction=0.15");
            } else {
                arguments.add("--gta4_native_upscaler=native");
            }
        }
        if (intent.hasExtra(EXTRA_DISABLE_DOF)) {
            arguments.removeIf(a -> a.startsWith("--gta4_disable_dof"));
            arguments.add("--gta4_disable_dof=" + intent.getBooleanExtra(EXTRA_DISABLE_DOF, true));
        }
        if (intent.hasExtra(EXTRA_MOTION_BLUR)) {
            arguments.removeIf(a -> a.startsWith("--gta4_motion_blur"));
            arguments.add("--gta4_motion_blur=" + intent.getBooleanExtra(EXTRA_MOTION_BLUR, false));
        }
        if (intent.hasExtra(EXTRA_MODERN_SHADERS)) {
            arguments.removeIf(a -> a.startsWith("--gta4_modern_shaders"));
            arguments.add("--gta4_modern_shaders="
                    + intent.getBooleanExtra(EXTRA_MODERN_SHADERS, false));
        }
        if (intent.hasExtra(EXTRA_SHADOW_SIZE)) {
            int shadowSize = intent.getIntExtra(EXTRA_SHADOW_SIZE, 256);
            arguments.removeIf(a -> a.startsWith("--gta4_shadow_map_base_size"));
            arguments.add("--gta4_shadow_map_base_size=" + shadowSize);
        }
        if (intent.hasExtra(EXTRA_REFLECTION_RES)) {
            String reflRes = intent.getStringExtra(EXTRA_REFLECTION_RES);
            if (reflRes != null && !reflRes.isEmpty()) {
                arguments.removeIf(a -> a.startsWith("--gta4_reflection_resolution="));
                arguments.add("--gta4_reflection_resolution=" + reflRes);
            }
        }
        if (intent.hasExtra(EXTRA_TOUCH_CONTROLS)) {
            String touchMode = intent.getStringExtra(EXTRA_TOUCH_CONTROLS);
            if (touchMode != null && !touchMode.isEmpty()) {
                arguments.removeIf(a -> a.startsWith("--touch_controls="));
                arguments.add("--touch_controls=" + touchMode);
            }
        }
        if (intent.hasExtra(EXTRA_SONY_ENABLED)) {
            arguments.removeIf(a -> a.startsWith("--gta4_sony_enabled"));
            arguments.add("--gta4_sony_enabled=" + intent.getBooleanExtra(EXTRA_SONY_ENABLED, true));
        }
        float drawDist = intent.getFloatExtra(EXTRA_DRAW_DIST, -1.0f);
        if (drawDist > 0.0f) {
            arguments.removeIf(a -> a.startsWith("--gta4_draw_distance_scale"));
            arguments.add(String.format(Locale.ROOT, "--gta4_draw_distance_scale=%.2f", drawDist));
        }
        float density = intent.getFloatExtra(EXTRA_DENSITY_SCALE, -1.0f);
        if (density > 0.0f) {
            String d = String.format(Locale.ROOT, "%.2f", density);
            arguments.removeIf(a -> a.startsWith("--gta4_traffic_density_scale")
                    || a.startsWith("--gta4_parked_car_density_scale")
                    || a.startsWith("--gta4_ped_density_scale")
                    || a.startsWith("--gta4_scenario_ped_density_scale"));
            arguments.add("--gta4_traffic_density_scale=" + d);
            arguments.add("--gta4_parked_car_density_scale=" + d);
            arguments.add("--gta4_ped_density_scale=" + d);
            arguments.add("--gta4_scenario_ped_density_scale=" + d);
        }
        // Only adds: safe mode can also come from args.txt (scripts/regress.sh --safe).
        if (intent.getBooleanExtra(EXTRA_SAFE_MODE, false)) arguments.add("--gta4_safe_mode=true");
        arguments.removeIf(a -> a.startsWith("--android_thermal_guard"));
        arguments.add("--android_thermal_guard="
                + intent.getBooleanExtra(EXTRA_THERMAL_GUARD, false));
        if (intent.getBooleanExtra(EXTRA_HALF_DRAW_DISTANCE, false)) {
            // Fixed: the dynamic controller would lower it further.
            arguments.removeIf(a -> a.startsWith("--gta4_draw_distance_scale")
                    || a.startsWith("--gta4_dynamic_draw_distance="));
            arguments.add("--gta4_draw_distance_scale=0.5");
            arguments.add("--gta4_dynamic_draw_distance=false");
        }
        arguments.removeIf(a -> a.startsWith("--android_benchmark_report"));
        arguments.add("--android_benchmark_report="
                + intent.getBooleanExtra(EXTRA_BENCHMARK_LOG, true));
        if (intent.getBooleanExtra(EXTRA_FAST_STREAMING, true)
                && !intent.getBooleanExtra(EXTRA_SAFE_MODE, false)) {
            arguments.removeIf(a -> a.startsWith("--gta4_streaming_modern")
                    || a.startsWith("--gta4_streaming_deadline_order")
                    || a.startsWith("--gta4_streaming_budget_scale")
                    || a.startsWith("--gta4_streaming_physical_reserve_mb")
                    || a.startsWith("--gta4_streaming_preload_min")
                    || a.startsWith("--gta4_streaming_preload_max")
                    || a.startsWith("--gta4_streaming_prefetch_pending_limit"));
            arguments.add("--gta4_streaming_modern=true");
            arguments.add("--gta4_streaming_deadline_order=true");
            arguments.add("--gta4_streaming_budget_scale=2.5");
            arguments.add("--gta4_streaming_physical_reserve_mb=16");
            arguments.add("--gta4_streaming_preload_min=175.0");
            arguments.add("--gta4_streaming_preload_max=360.0");
            arguments.add("--gta4_streaming_prefetch_pending_limit=512");
        }
        arguments.add("--gta4_native_water_reflection_interval=" + water);
        arguments.add("--gta4_native_environment_reflection_interval=" + environment);
    }

    static int detectAdrenoGen(String kgslModel) {
        if (kgslModel == null) return -1;
        for (int i = 0; i + 2 < kgslModel.length(); ++i) {
            char c0 = kgslModel.charAt(i);
            char c1 = kgslModel.charAt(i + 1);
            char c2 = kgslModel.charAt(i + 2);
            if (c0 >= '5' && c0 <= '9' && Character.isDigit(c1) && Character.isDigit(c2)) {
                return c0 - '0';
            }
        }
        return -1;
    }

    /** Configures Turnip TU_DEBUG + env.txt and returns the active Vulkan driver mode. */
    static String configureDriverEnvironment(Intent intent, File dataRoot) {
        // GTA IV issues ~45-50 render passes/frame (shadows, water/env reflections, postfx);
        // Turnip sysmem eliminates heavy GMEM tile bin/load/store overhead across Adreno 6xx/7xx+.
        String turnipMode = intent != null ? intent.getStringExtra(EXTRA_TURNIP_MODE) : null;
        if (turnipMode == null) turnipMode = "auto";
        int adrenoGen = detectAdrenoGen(readFirstLine(new File("/sys/class/kgsl/kgsl-3d0/gpu_model")));
        if ("sysmem".equals(turnipMode) || ("auto".equals(turnipMode) && adrenoGen > 0)) {
            setenv("TU_DEBUG", "sysmem");
            Log.i(TAG, "Turnip mode=" + turnipMode + " adrenoGen=" + adrenoGen + " (TU_DEBUG=sysmem)");
        } else {
            try {
                Os.unsetenv("TU_DEBUG");
            } catch (ErrnoException ignored) {
            }
            Log.i(TAG, "Turnip mode=" + turnipMode + " adrenoGen=" + adrenoGen + " (using FlexRender/GMEM)");
        }
        applyEnvironmentFile(new File(dataRoot, "env.txt"));
        String driver = readFirstLine(new File(dataRoot, "driver.txt"));
        String lower = driver == null ? "" : driver.toLowerCase(Locale.ROOT);
        if (lower.startsWith(DriverBridge.CUSTOM_PREFIX)) {
            return DriverBridge.CUSTOM_PREFIX
                    + driver.substring(DriverBridge.CUSTOM_PREFIX.length()).trim();
        }
        if (lower.equals(DriverBridge.SYSTEM)) {
            return DriverBridge.SYSTEM;
        }
        if (!lower.isEmpty() && !lower.equals(DriverBridge.TURNIP)) {
            Log.w(TAG, "unknown driver.txt value \"" + driver + "\", using Turnip");
        }
        return DriverBridge.TURNIP;
    }

    static File resolveDataRoot(Context context) {
        if (Installer.hasFileAccess(context)) {
            File root = new File(android.os.Environment.getExternalStorageDirectory(), "gtaiv");
            if (root.isDirectory() || root.mkdirs()) {
                return root;
            }
        }
        File external = context.getExternalFilesDir(null);
        return external != null ? external : context.getFilesDir();
    }

    /**
     * Resolves the game/saves/config directory inside {@code dataRoot}:
     * uses {@code HashCity/} if installed there, otherwise auto-detects an existing
     * {@code LibertyRecomp/game} installation (zero-copy), defaulting fresh installs
     * to {@code HashCity/}.
     */
    static File resolveAppDir(File dataRoot) {
        File hashCity = new File(dataRoot, "HashCity");
        File legacy = new File(dataRoot, "LibertyRecomp");
        if (new File(hashCity, "game").isDirectory()) return hashCity;
        if (new File(legacy, "game").isDirectory()) return legacy;
        return hashCity;
    }

    private void prepareEnvironment() {
        File dataRoot = resolveDataRoot(this);
        File appDir = resolveAppDir(dataRoot);
        mDataRoot = dataRoot;
        File resources = new File(getFilesDir(), RESOURCES);
        try {
            syncResources(this);
        } catch (IOException e) {
            Log.e(TAG, "copying bundled resources failed", e);
        }
        setenv("XDG_DATA_HOME", dataRoot.getAbsolutePath());
        setenv("HOME", dataRoot.getAbsolutePath());
        setenv("HASHCITY_APP_DIR", appDir.getAbsolutePath());
        File mesaCache = new File(getCacheDir(), "mesa_shader_cache");
        //noinspection ResultOfMethodCallIgnored
        mesaCache.mkdirs();
        setenv("XDG_CACHE_HOME", getCacheDir().getAbsolutePath());
        setenv("MESA_SHADER_CACHE_DIR", mesaCache.getAbsolutePath());
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "512M");
        setenv("MESA_SHADER_CACHE_DISABLE", "false");
        setenv("REX_RESOURCES_DIR", resources.getAbsolutePath());
        Intent launchIntent = getIntent();
        if (launchIntent != null && !launchIntent.getBooleanExtra(EXTRA_FAST_STREAMING, true)) {
            setenv("LIBERTY_ARCHIVE_CACHE_MB", "0");
        }
        mDriverText = readFirstLine(new File(dataRoot, "driver.txt"));
        mDriverMode = configureDriverEnvironment(getIntent(), dataRoot);
        File argsFile = new File(dataRoot, "args.txt");
        if (!argsFile.isFile()) {
            // First launch: start from the tuned handheld profile bundled in
            // the APK; the copy stays editable next to LibertyRecomp/.
            try {
                copyAssetTree(getAssets(), DEFAULT_ARGS, argsFile);
            } catch (IOException e) {
                Log.e(TAG, "writing default args failed", e);
            }
        }
        migrateArguments(argsFile);
        migrateConfig(new File(appDir, "native.toml"));
        List<String> arguments = new ArrayList<>(Arrays.asList(readArguments(argsFile)));
        File internalCacheDir = resolveInternalShaderCacheDir(this);
        migrateLegacyShaderCache(dataRoot, internalCacheDir);
        arguments.removeIf(a -> a.startsWith("--cache_root"));
        arguments.add("--cache_root=" + internalCacheDir.getAbsolutePath());
        boolean hasAudioQFrames = false;
        for (String argument : arguments) {
            if (argument.startsWith("--audio_maxqframes")) {
                hasAudioQFrames = true;
                break;
            }
        }
        if (!hasAudioQFrames && isBluetoothAudioSinkActive()) {
            arguments.add("--audio_maxqframes=48");
            Log.i(TAG, "Bluetooth audio sink detected -> --audio_maxqframes=48");
        }
        // The runtime's own log (warnings and errors at the default level) goes
        // to logcat and Liberty Recompiled/logs, and ends up in crash reports.
        // Both switches together: categories without --diagnostics=true make
        // the runtime refuse to start.
        boolean diagnosticsSet = false;
        for (String argument : arguments) {
            if (argument.startsWith("--diagnostics")) diagnosticsSet = true;
        }
        // "Play (Debug Log)" from the launcher: the runtime logs at info level
        // and the whole process log is recorded into files/debug_logs/.
        applyPerformanceTestArguments(arguments);
        mDebugLog = getIntent() != null && getIntent().getBooleanExtra(EXTRA_DEBUG_LOG, false);
        if (mDebugLog) {
            arguments.removeIf(a -> a.startsWith("--diagnostics") || a.startsWith("--log_level"));
            diagnosticsSet = false;
            arguments.add("--log_level=info");
            mDebugLogFile = DebugLog.start(dataRoot);
        }
        if (!diagnosticsSet) {
            arguments.add("--diagnostics=true");
            arguments.add("--diagnostics_categories=logging");
        }
        addInstallSources(new File(dataRoot, "install"), arguments);
        int parsedW = 0;
        int parsedH = 0;
        for (int i = arguments.size() - 1; i >= 0; --i) {
            String argument = arguments.get(i);
            if (!argument.startsWith(SURFACE_ARGUMENT)) continue;
            arguments.remove(i);  // Java-side setting; stretch on native surface via video mode.
            String[] size = argument.substring(SURFACE_ARGUMENT.length()).split("x");
            try {
                if (size.length == 2) {
                    parsedW = Integer.parseInt(size[0].trim());
                    parsedH = Integer.parseInt(size[1].trim());
                }
            } catch (NumberFormatException e) {
                Log.w(TAG, "bad " + argument);
            }
        }
        if (parsedW > 0 && parsedH > 0) {
            arguments.removeIf(a -> a.startsWith("--video_mode_width")
                    || a.startsWith("--video_mode_height")
                    || a.startsWith("--present_letterbox"));
            arguments.add("--video_mode_width=" + parsedW);
            arguments.add("--video_mode_height=" + parsedH);
            arguments.add("--present_letterbox=false");
        }
        mArguments = arguments.toArray(new String[0]);
        Log.i(TAG, "data=" + dataRoot + " resources=" + resources
                + " args=" + mArguments.length + " driver=" + mDriverMode);
    }

    /**
     * Optional NAME=value lines (e.g. Turnip's TU_DEBUG) exported before the
     * Vulkan driver loads; '#' starts a comment.
     */
    static void applyEnvironmentFile(File file) {
        if (!file.isFile()) {
            return;
        }
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null) {
                line = cleanLine(line);
                int equals = line.indexOf('=');
                if (line.isEmpty() || line.startsWith("#") || equals <= 0) {
                    continue;
                }
                String name = line.substring(0, equals).trim();
                String value = line.substring(equals + 1).trim();
                setenv(name, value);
                Log.i(TAG, "env " + name + "=" + value);
            }
        } catch (IOException e) {
            Log.e(TAG, "reading " + file + " failed", e);
        }
    }

    /**
     * The SDL file picker returns content:// URIs the installer cannot read, so
     * sources are taken from files/install/ (writable over USB without any
     * storage permission): the first *.iso is the disc, any other file the
     * title update. Explicit --install_* lines in args.txt win.
     */
    private static void addInstallSources(File dir, List<String> arguments) {
        if (!dir.isDirectory()) {
            return;
        }
        for (String argument : arguments) {
            if (argument.startsWith("--install_")) {
                return;
            }
        }
        File[] files = dir.listFiles();
        if (files == null) {
            return;
        }
        File disc = null;
        File update = null;
        for (File file : files) {
            if (!file.isFile() || file.getName().startsWith(".")) {
                continue;
            }
            if (file.getName().toLowerCase(java.util.Locale.ROOT).endsWith(".iso")) {
                if (disc == null) disc = file;
            } else if (update == null || file.length() > update.length()) {
                update = file;
            }
        }
        if (disc != null) {
            arguments.add("--install_game_source=" + disc.getAbsolutePath());
            Log.i(TAG, "install disc " + disc);
        }
        if (update != null) {
            arguments.add("--install_update_source=" + update.getAbsolutePath());
            Log.i(TAG, "install title update " + update);
        }
    }

    static void setenv(String name, String value) {
        try {
            Os.setenv(name, value, true);
        } catch (ErrnoException e) {
            Log.e(TAG, "setenv " + name + " failed", e);
        }
    }

    /**
     * Re-copies the bundled resources into files/Resources whenever the
     * installed APK changes, and returns that folder. Shared with the
     * launcher's installer, which needs the RPF key from it.
     */
    static synchronized File syncResources(Context context) throws IOException {
        File target = new File(context.getFilesDir(), RESOURCES);
        String stamp;
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            stamp = info.versionCode + ":" + info.lastUpdateTime;
        } catch (Exception e) {
            stamp = "unknown";
        }
        File stampFile = new File(target, RESOURCES_STAMP);
        if (stamp.equals(readFirstLine(stampFile))) {
            return target;
        }
        deleteRecursively(target);
        copyAssetTree(context.getAssets(), RESOURCES, target);
        try (OutputStream out = new FileOutputStream(stampFile)) {
            out.write(stamp.getBytes(StandardCharsets.UTF_8));
        }
        Log.i(TAG, "bundled resources copied to " + target);
        return target;
    }

    private static void copyAssetTree(AssetManager assets, String path, File target)
            throws IOException {
        String[] children = assets.list(path);
        if (children == null || children.length == 0) {
            File parent = target.getParentFile();
            if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                throw new IOException("cannot create " + parent);
            }
            try (InputStream in = assets.open(path);
                 OutputStream out = new FileOutputStream(target)) {
                byte[] buffer = new byte[64 * 1024];
                int read;
                while ((read = in.read(buffer)) > 0) {
                    out.write(buffer, 0, read);
                }
            }
            return;
        }
        if (!target.isDirectory() && !target.mkdirs()) {
            throw new IOException("cannot create " + target);
        }
        for (String child : children) {
            copyAssetTree(assets, path + "/" + child, new File(target, child));
        }
    }

    private static void deleteRecursively(File file) {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) {
                deleteRecursively(child);
            }
        }
        if (file.exists() && !file.delete()) {
            Log.w(TAG, "cannot delete " + file);
        }
    }

    static String readFirstLine(File file) {
        if (!file.isFile()) {
            return null;
        }
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line = reader.readLine();
            return line == null ? null : cleanLine(line);
        } catch (IOException e) {
            return null;
        }
    }

    /**
     * Trims a line of a settings file, including the byte-order mark some
     * editors (Windows Notepad among them) put at the start of a file.
     */
    private static String cleanLine(String line) {
        return line.replace("\uFEFF", "").trim();
    }

    /**
     * Earlier defaults replaced in args.txt files copied by older versions.
     * Only the exact old line is rewritten; edited values are left alone.
     */
    private static final String[][] ARGUMENT_MIGRATIONS = {
            // 0.5.7.9: dynamic draw distance floor 0.80 (0.75 broke dynamic
            // shadows; 0.85 was an interim default of test builds).
            {"--gta4_dynamic_draw_distance_min=0.75", "--gta4_dynamic_draw_distance_min=0.80"},
            {"--gta4_dynamic_draw_distance_min=0.85", "--gta4_dynamic_draw_distance_min=0.80"},
            // 0.5.9.1: the in-game Display menu owns these settings (their
            // Android defaults are now built in). Copied default lines
            // outranked its saved choices on every launch; a null target drops
            // the line. Edited values stay.
            {"--gta4_native_upscaler=native", null},
            {"--gta4_native_anti_aliasing=fxaa", null},
            {"--gta4_draw_distance_scale=1.0", null},
            {"--gta4_shadow_map_base_size=256", null},
            {"--gta4_reflection_resolution=original", null},
            {"--gta4_frame_limit=30", null},
            {"--gta4_motion_blur=false", null},
            {"# Native 720p (the console's resolution); the presenter scales it to the panel.", null},
            {"--gta4_output_height_cap=720", null},
            {"# 30 FPS with VSync: 30 divides the 60 Hz panel evenly.", null},
            {"--gta4_present_mode=vsync", null},
            {"--gta4_fsr1_quality=quality", null},
    };

    /**
     * Lines the runtime saved into its config from those old launch defaults
     * (it saves every non-default value); the Display menu never writes them.
     * native.toml's cap kept capping the menu's resolution choice at 720 lines.
     */
    private static final String[] CONFIG_LINE_REMOVALS = {
            "gta4_output_height_cap = 720",
    };

    /**
     * Saved values reset once, on the first launch of 0.5.9.1: until then the
     * launch defaults overrode them, so a heavy choice made in the Display
     * menu never took effect (a 1024 shadow base is a 5120x5120 atlas, ~10
     * FPS on an Adreno 650). Afterwards the menu's choices apply and stay.
     */
    private static final String[] CONFIG_ONE_TIME_RESETS = {
            "gta4_shadow_map_base_size", "gta4_reflection_resolution",
    };
    private static final String CONFIG_RESET_MARKER = ".display_settings_0591";

    private static void migrateConfig(File file) {
        if (!file.isFile()) return;
        try {
            List<String> lines = Files.readAllLines(file.toPath(), StandardCharsets.UTF_8);
            boolean changed = false;
            for (String removal : CONFIG_LINE_REMOVALS) {
                changed |= lines.removeIf(line -> cleanLine(line).equals(removal));
            }
            File marker = new File(file.getParentFile(), CONFIG_RESET_MARKER);
            if (!marker.exists()) {
                for (String key : CONFIG_ONE_TIME_RESETS) {
                    changed |= lines.removeIf(line -> {
                        String clean = cleanLine(line);
                        return clean.startsWith(key + " =") || clean.startsWith(key + "=");
                    });
                }
                try {
                    marker.createNewFile();
                } catch (IOException e) {
                    Log.w(TAG, "cannot create " + marker, e);
                }
            }
            if (changed) {
                Files.write(file.toPath(), lines, StandardCharsets.UTF_8);
                Log.i(TAG, "removed old launch defaults from " + file);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot update " + file, e);
        }
    }

    private static void migrateArguments(File file) {
        if (!file.isFile()) return;
        try {
            List<String> lines = Files.readAllLines(file.toPath(), StandardCharsets.UTF_8);
            boolean changed = false;
            for (int i = lines.size() - 1; i >= 0; --i) {
                for (String[] migration : ARGUMENT_MIGRATIONS) {
                    if (cleanLine(lines.get(i)).equals(migration[0])) {
                        if (migration[1] == null) {
                            lines.remove(i);
                        } else {
                            lines.set(i, migration[1]);
                        }
                        changed = true;
                        break;
                    }
                }
            }
            if (changed) {
                Files.write(file.toPath(), lines, StandardCharsets.UTF_8);
                Log.i(TAG, "updated old defaults in " + file);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot update " + file, e);
        }
    }

    /** One argument per line; blank lines and lines starting with '#' are skipped. */
    private static String[] readArguments(File file) {
        List<String> arguments = new ArrayList<>();
        if (file.isFile()) {
            try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                    new FileInputStream(file), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    line = cleanLine(line);
                    if (!line.isEmpty() && !line.startsWith("#")) {
                        arguments.add(line);
                    }
                }
            } catch (IOException e) {
                Log.w(TAG, "cannot read " + file, e);
            }
        }
        return arguments.toArray(new String[0]);
    }

    @SuppressWarnings("deprecation")
    private void hideSystemBars() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }
}
