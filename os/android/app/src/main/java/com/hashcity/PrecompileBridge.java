package com.hashcity;

import android.content.Context;
import android.system.Os;
import android.util.Log;

import java.io.File;

/**
 * Native bridge for offline shader, pipeline, RPF index, and button-prompt precompilation
 * inside the isolated {@code :precompile} process.
 */
final class PrecompileBridge {

    private static final String TAG = "HashCityPrecompile";
    private static volatile boolean sLoaded;
    private static String sLoadError;

    private PrecompileBridge() {}

    static boolean isLoaded() {
        return sLoaded;
    }

    static native String nativePrecompileGraphics(
            String cacheRoot, String resourcesDir, boolean includeTemporal,
            boolean clearOldDriverCaches);

    static native long[] nativeGetProgress();

    static native void nativeCancel();

    static native boolean nativePrebuildButtonPrompts(
            String gameRoot, String cacheRoot, String variant);

    static synchronized boolean load(Context context) {
        if (sLoaded) return true;
        try {
            File resources = HashCityActivity.syncResources(context);
            Os.setenv("REX_RESOURCES_DIR", resources.getAbsolutePath(), true);
            System.loadLibrary("rexruntime");
            System.loadLibrary("rexgpu-gta4-native");
            System.loadLibrary("liberty_install");
            sLoaded = true;
        } catch (Throwable t) {
            sLoadError = t.getMessage();
            Log.e(TAG, "precompile libraries unavailable", t);
        }
        return sLoaded;
    }

    static String loadError() {
        return sLoadError;
    }
}
