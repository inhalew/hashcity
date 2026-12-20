package com.hashcity;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/**
 * Isolated {@code :precompile} process that warms Vulkan SPIR-V shaders, compiles all
 * pipeline recipes into the F2FS VkPipelineCache + Turnip Mesa cache, indexes/validates
 * game RPF archives (with OS page-cache prefetch for resident audio), and pre-builds the
 * active controller's button-prompt archive before gameplay starts.
 */
public class PrecompileActivity extends Activity {

    private static final String TAG = "HashCityPrecompile";
    static final String PRECOMPILE_STATE_FILE = "precompile_state.json";
    static final String EXTRA_FINGERPRINT = "precompile_fingerprint";
    static final String EXTRA_SUMMARY = "precompile_summary";
    static final String EXTRA_ERROR = "precompile_error";

    private final Handler mMain = new Handler(Looper.getMainLooper());
    private TextView mPhase;
    private TextView mDetail;
    private ProgressBar mBar;
    private volatile boolean mDone;
    private volatile boolean mCancelRequested;
    private long mStartedMs;
    private volatile String mJavaPhaseLabel;
    private volatile int mJavaProgressPct = -1;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        hideSystemBars();
        setContentView(buildLayout());
        mStartedMs = System.currentTimeMillis();
        startPrecompile();
    }

    @Override
    protected void onDestroy() {
        mMain.removeCallbacksAndMessages(null);
        super.onDestroy();
        // Keep the isolated :precompile process single-shot so fresh driver/memory state is reclaimed.
        android.os.Process.killProcess(android.os.Process.myPid());
    }

    private View buildLayout() {
        LinearLayout outer = new LinearLayout(this);
        outer.setOrientation(LinearLayout.VERTICAL);
        outer.setGravity(Gravity.CENTER);
        outer.setBackgroundColor(color(R.color.picker_bg));
        outer.setPadding(dp(32), dp(24), dp(32), dp(24));

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(22), dp(18), dp(22), dp(18));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(color(R.color.picker_card));
        bg.setCornerRadius(dp(12));
        card.setBackground(bg);

        TextView title = new TextView(this);
        title.setText("Preparing Shaders, Pipelines & Audio Caches...");
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setTextColor(color(R.color.picker_text));
        card.addView(title);

        mPhase = new TextView(this);
        mPhase.setText("Initializing Vulkan driver...");
        mPhase.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        mPhase.setTextColor(color(R.color.picker_text));
        LinearLayout.LayoutParams phaseP = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        phaseP.topMargin = dp(10);
        card.addView(mPhase, phaseP);

        mBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        mBar.setMax(1000);
        mBar.setProgress(0);
        LinearLayout.LayoutParams barP = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        barP.topMargin = dp(12);
        card.addView(mBar, barP);

        mDetail = new TextView(this);
        mDetail.setText("Please wait...");
        mDetail.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        mDetail.setTextColor(color(R.color.picker_muted));
        LinearLayout.LayoutParams detP = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        detP.topMargin = dp(6);
        card.addView(mDetail, detP);

        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setGravity(Gravity.END);
        Button cancel = new Button(this);
        cancel.setText("Cancel");
        cancel.setAllCaps(false);
        cancel.setTextColor(color(R.color.picker_text));
        GradientDrawable btnBg = new GradientDrawable();
        btnBg.setColor(0xFF30363D);
        btnBg.setCornerRadius(dp(8));
        cancel.setBackground(btnBg);
        cancel.setOnClickListener(v -> {
            cancel.setEnabled(false);
            mCancelRequested = true;
            mPhase.setText("Cancelling...");
            if (PrecompileBridge.isLoaded()) {
                PrecompileBridge.nativeCancel();
            }
        });
        btnRow.addView(cancel, new LinearLayout.LayoutParams(dp(120), dp(42)));
        LinearLayout.LayoutParams rowP = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rowP.topMargin = dp(14);
        card.addView(btnRow, rowP);

        outer.addView(card, new LinearLayout.LayoutParams(
                Math.min(dp(560), (int) (getResources().getDisplayMetrics().widthPixels * 0.85f)),
                ViewGroup.LayoutParams.WRAP_CONTENT));
        return outer;
    }

    private void startPrecompile() {
        mMain.postDelayed(this::pollProgress, 80);
        new Thread(() -> {
            Context appCtx = getApplicationContext();
            File dataRoot = HashCityActivity.resolveDataRoot(appCtx);
            File appDir = HashCityActivity.resolveAppDir(dataRoot);
            File gameRoot = new File(appDir, "game");
            File dlcRoot = new File(appDir, "dlc");
            File internalCacheDir = HashCityActivity.resolveInternalShaderCacheDir(appCtx);
            HashCityActivity.migrateLegacyShaderCache(dataRoot, internalCacheDir);

            File mesaCache = new File(appCtx.getCacheDir(), "mesa_shader_cache");
            //noinspection ResultOfMethodCallIgnored
            mesaCache.mkdirs();
            HashCityActivity.setenv("XDG_DATA_HOME", dataRoot.getAbsolutePath());
            HashCityActivity.setenv("HOME", dataRoot.getAbsolutePath());
            HashCityActivity.setenv("HASHCITY_APP_DIR", appDir.getAbsolutePath());
            HashCityActivity.setenv("XDG_CACHE_HOME", appCtx.getCacheDir().getAbsolutePath());
            HashCityActivity.setenv("MESA_SHADER_CACHE_DIR", mesaCache.getAbsolutePath());
            HashCityActivity.setenv("MESA_SHADER_CACHE_MAX_SIZE", "512M");
            HashCityActivity.setenv("MESA_SHADER_CACHE_DISABLE", "false");

            String driverMode = HashCityActivity.configureDriverEnvironment(getIntent(), dataRoot);
            String driverStatus = DriverBridge.initialize(appCtx, driverMode);
            String unusable = DriverBridge.unusableReason(driverStatus);
            if (unusable != null) {
                finishWithError(unusable);
                return;
            }

            if (!PrecompileBridge.load(appCtx)) {
                finishWithError(PrecompileBridge.loadError() != null
                        ? PrecompileBridge.loadError() : "Failed to load native precompiler");
                return;
            }
            if (mCancelRequested) {
                finishWithError("Cancelled");
                return;
            }

            File resourcesDir = new File(appCtx.getFilesDir(), "Resources");
            String gfxJson = PrecompileBridge.nativePrecompileGraphics(
                    internalCacheDir.getAbsolutePath(), resourcesDir.getAbsolutePath(),
                    false, false);
            JSONObject gfxObj;
            try {
                gfxObj = new JSONObject(gfxJson);
            } catch (Exception e) {
                finishWithError("Invalid native precompile output: " + e.getMessage());
                return;
            }
            if (!gfxObj.optBoolean("ok", false)) {
                finishWithError(gfxObj.optString("error", "Precompilation failed"));
                return;
            }
            if (mCancelRequested) {
                finishWithError("Cancelled");
                return;
            }

            // Phase 4: Index & validate RPF archives + prefetch small resident audio banks.
            mJavaPhaseLabel = "Indexing RPF archives & warming resident audio...";
            mJavaProgressPct = 92;
            File rpfIndexFile = new File(internalCacheDir, "rpf_index.json");
            String rpfJson = Installer.nativeInspectRpfArchives(
                    gameRoot.getAbsolutePath(), dlcRoot.getAbsolutePath(),
                    rpfIndexFile.getAbsolutePath());
            int rpfValid = 0, rpfTotal = 0;
            try {
                JSONObject rpfObj = new JSONObject(rpfJson);
                rpfValid = rpfObj.optInt("valid", 0);
                rpfTotal = rpfObj.optInt("total", 0);
            } catch (Exception ignored) {
            }
            if (mCancelRequested) {
                finishWithError("Cancelled");
                return;
            }

            // Phase 5: Prebuild active button prompts archive.
            mJavaPhaseLabel = "Preparing controller prompts cache...";
            mJavaProgressPct = 97;
            String promptVariant = detectPreferredPromptVariant(appCtx);
            PrecompileBridge.nativePrebuildButtonPrompts(
                    gameRoot.getAbsolutePath(), internalCacheDir.getAbsolutePath(), promptVariant);

            mJavaProgressPct = 100;
            long elapsedMs = System.currentTimeMillis() - mStartedMs;
            int shadersWarmed = gfxObj.optInt("shadersWarmed", 0);
            int pipelinesCompiled = gfxObj.optInt("pipelinesCompiled", 0);
            int recipesLoaded = gfxObj.optInt("recipesLoaded", 0);
            long cacheBytes = gfxObj.optLong("pipelineCacheBytes", 0);
            String summary = String.format(Locale.ROOT,
                    "Ready · %d shaders · %d/%d pipelines · %d/%d RPF · %.1fs",
                    shadersWarmed, pipelinesCompiled, recipesLoaded, rpfValid, rpfTotal,
                    elapsedMs / 1000.0);

            String fingerprint = getIntent().getStringExtra(EXTRA_FINGERPRINT);
            if (fingerprint == null || fingerprint.isEmpty()) {
                fingerprint = computeFingerprint(appCtx, dataRoot, driverMode);
            }
            saveState(internalCacheDir, fingerprint, shadersWarmed, pipelinesCompiled,
                    recipesLoaded, rpfValid, rpfTotal, cacheBytes, elapsedMs, driverMode);
            Log.i(TAG, "Precompile complete: " + summary);

            mDone = true;
            mMain.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                Intent result = new Intent();
                result.putExtra(EXTRA_SUMMARY, summary);
                setResult(RESULT_OK, result);
                finish();
            });
        }, "OfflinePrecompile").start();
    }

    private void pollProgress() {
        if (mDone) return;
        double sec = (System.currentTimeMillis() - mStartedMs) / 1000.0;
        if (mJavaPhaseLabel != null) {
            mPhase.setText(mJavaPhaseLabel);
            if (mJavaProgressPct >= 0) mBar.setProgress(mJavaProgressPct * 10);
            mDetail.setText(String.format(Locale.ROOT, "%d%% · %.1fs elapsed", mJavaProgressPct, sec));
        } else if (!PrecompileBridge.isLoaded()) {
            mPhase.setText("1/5 Initializing Vulkan driver...");
            mBar.setProgress(20);
            mDetail.setText(String.format(Locale.ROOT, "%.1fs elapsed", sec));
        } else {
            long[] p = PrecompileBridge.nativeGetProgress();
            if (p != null && p.length >= 6) {
                int phase = (int) p[0];
                long done = p[1];
                long total = Math.max(1L, p[2]);
                long shadersWarmed = p[3];
                long pipesCompiled = p[4];
                long recipesTotal = p[5];
                if (phase <= 1) {
                    mPhase.setText("1/5 Initializing Vulkan driver & cache...");
                    mBar.setProgress(30);
                    mDetail.setText(String.format(Locale.ROOT, "%.1fs elapsed", sec));
                } else if (phase == 2) {
                    int pct = (int) Math.min(55, 5 + (done * 50L) / total);
                    mPhase.setText("2/5 Warming SPIR-V shaders & overrides...");
                    mBar.setProgress(pct * 10);
                    mDetail.setText(String.format(Locale.ROOT, "%d / %d shaders · %.1fs",
                            shadersWarmed, total, sec));
                } else if (phase == 3) {
                    int pct = (int) Math.min(90, 55 + (done * 35L) / total);
                    mPhase.setText("3/5 Compiling Vulkan graphics pipelines...");
                    mBar.setProgress(pct * 10);
                    mDetail.setText(String.format(Locale.ROOT, "%d / %d pipelines · %.1fs",
                            pipesCompiled, recipesTotal, sec));
                }
            }
        }
        mMain.postDelayed(this::pollProgress, 80);
    }

    private void finishWithError(String error) {
        Log.e(TAG, "precompile failed: " + error);
        mDone = true;
        mMain.post(() -> {
            if (isFinishing() || isDestroyed()) return;
            Intent res = new Intent();
            res.putExtra(EXTRA_ERROR, error);
            setResult(RESULT_CANCELED, res);
            finish();
        });
    }

    private static void saveState(File cacheDir, String fingerprint, int shaders, int pipelines,
                                  int recipes, int rpfValid, int rpfTotal, long cacheBytes,
                                  long elapsedMs, String driverMode) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("fingerprint", fingerprint);
            obj.put("shadersWarmed", shaders);
            obj.put("pipelinesCompiled", pipelines);
            obj.put("recipesLoaded", recipes);
            obj.put("rpfValid", rpfValid);
            obj.put("rpfTotal", rpfTotal);
            obj.put("pipelineCacheBytes", cacheBytes);
            obj.put("elapsedMs", elapsedMs);
            obj.put("driver", driverMode);
            obj.put("timestamp", System.currentTimeMillis());
            File out = new File(cacheDir, PRECOMPILE_STATE_FILE);
            File tmp = new File(cacheDir, PRECOMPILE_STATE_FILE + ".tmp");
            try (FileOutputStream fos = new FileOutputStream(tmp)) {
                fos.write(obj.toString().getBytes(StandardCharsets.UTF_8));
            }
            //noinspection ResultOfMethodCallIgnored
            out.delete();
            //noinspection ResultOfMethodCallIgnored
            tmp.renameTo(out);
        } catch (Throwable t) {
            Log.w(TAG, "saving precompile state failed", t);
        }
    }

    static JSONObject readSavedState(Context context) {
        File state = new File(HashCityActivity.resolveInternalShaderCacheDir(context),
                PRECOMPILE_STATE_FILE);
        if (!state.isFile()) return null;
        try (FileInputStream fis = new FileInputStream(state)) {
            byte[] data = new byte[(int) Math.min(state.length(), 65536)];
            int n = fis.read(data);
            if (n <= 0) return null;
            return new JSONObject(new String(data, 0, n, StandardCharsets.UTF_8));
        } catch (Throwable ignored) {
            return null;
        }
    }

    /**
     * Builds a deterministic fingerprint from APK version, native binaries, active Vulkan
     * driver & Turnip mode, graphics shader options, and every RPF/XEX file in game/ & dlc/.
     */
    static String computeFingerprint(Context context, File dataRoot, String driverMode) {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            try {
                PackageInfo info = context.getPackageManager().getPackageInfo(
                        context.getPackageName(), 0);
                long vc = Build.VERSION.SDK_INT >= 28 ? info.getLongVersionCode() : info.versionCode;
                md.update(("apk:" + vc + ":" + info.lastUpdateTime + "\n").getBytes(StandardCharsets.UTF_8));
            } catch (Exception ignored) {
            }
            String nativeDir = context.getApplicationInfo().nativeLibraryDir;
            if (nativeDir != null) {
                for (String so : new String[] {"librexruntime.so", "librexgpu-gta4-native.so"}) {
                    File f = new File(nativeDir, so);
                    md.update((so + "|" + f.length() + "|" + f.lastModified() + "\n")
                            .getBytes(StandardCharsets.UTF_8));
                }
            }
            SharedPreferences perf = context.getSharedPreferences("hashcity_prefs", MODE_PRIVATE);
            String up = perf.getString("gfx_upscaler", "cas");
            if (up == null || up.isEmpty() || up.startsWith("fsr3")) up = "cas";
            String opts = "drv=" + driverMode
                    + "|turnip=" + perf.getString("turnip_mode", "auto")
                    + "|modern=" + perf.getBoolean("gfx_modern_shaders", false)
                    + "|up=" + up + "\n";
            md.update(opts.getBytes(StandardCharsets.UTF_8));

            File appDir = HashCityActivity.resolveAppDir(dataRoot);
            List<String> fileEntries = new ArrayList<>();
            collectGameSignatures(new File(appDir, "game"), "game", fileEntries);
            collectGameSignatures(new File(appDir, "dlc"), "dlc", fileEntries);
            Collections.sort(fileEntries);
            for (String e : fileEntries) {
                md.update(e.getBytes(StandardCharsets.UTF_8));
            }
            byte[] digest = md.digest();
            StringBuilder hex = new StringBuilder(digest.length * 2);
            for (byte b : digest) hex.append(String.format(Locale.ROOT, "%02x", b));
            return hex.toString();
        } catch (Throwable t) {
            return "";
        }
    }

    private static void collectGameSignatures(File dir, String prefix, List<String> out) {
        File[] list = dir.listFiles();
        if (list == null) return;
        for (File f : list) {
            String rel = prefix + "/" + f.getName();
            if (f.isDirectory()) {
                collectGameSignatures(f, rel, out);
            } else if (f.isFile()) {
                String lower = f.getName().toLowerCase(Locale.ROOT);
                if (lower.endsWith(".rpf") || lower.equals("default.xex")) {
                    out.add(rel + "|" + f.length() + "|" + f.lastModified() + "\n");
                }
            }
        }
    }

    private static String detectPreferredPromptVariant(Context context) {
        try {
            InputManager im = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
            if (im == null) return "xbox360";
            for (int id : im.getInputDeviceIds()) {
                InputDevice dev = im.getInputDevice(id);
                if (dev == null) continue;
                int sources = dev.getSources();
                boolean isPad = (sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                        || (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
                if (!isPad) continue;
                String name = dev.getName() == null ? "" : dev.getName().toLowerCase(Locale.ROOT);
                if (name.contains("dualsense") || (dev.getVendorId() == 0x054c && dev.getProductId() == 0x0ce6)) {
                    return "ps5";
                }
                if (name.contains("dualshock") || name.contains("wireless controller") || dev.getVendorId() == 0x054c) {
                    return "ps4";
                }
                if (name.contains("nintendo") || name.contains("pro controller") || name.contains("joy-con")) {
                    return "switch";
                }
                if (name.contains("xbox") && name.contains("one")) {
                    return "xbox_one";
                }
            }
        } catch (Throwable ignored) {
        }
        return "xbox360";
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

    private int color(int res) {
        return getResources().getColor(res, getTheme());
    }

    private int dp(int value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }
}
