package com.hashcity;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.hardware.input.InputManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.app.AlertDialog;
import android.view.WindowManager;
import android.widget.ImageView;
import android.widget.ProgressBar;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;

import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.Iterator;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/**
 * The first screen of the app: game status and installation, the Vulkan
 * driver choice and Play.
 *
 * <p>The driver has to be chosen before the game loads any native code
 * (DriverBridge sets it up once per process), so this is a plain Android
 * screen, and the game runs in its own process ({@code :game}). Play ends a
 * game process left from an earlier session first, so the selected driver
 * always takes effect.</p>
 *
 * <p>The choice is stored in {@code driver.txt}, which HashCityActivity reads:
 * {@code turnip} (bundled), {@code system}, or {@code custom:NAME} for a
 * driver package imported from a .zip into {@code files/drivers/NAME/}.</p>
 */
public class LauncherActivity extends Activity {

    private static final String TAG = "HashCityLauncher";
    private static final int REQUEST_DRIVER_ZIP = 1;
    private static final int REQUEST_DRIVER_PROBE = 2;
    private static final int REQUEST_PRECOMPILE = 3;
    private static final int REQUEST_BACKUP_SAVES = 4;
    private static final int REQUEST_RESTORE_SAVES = 5;
    private static final int REQUEST_FILE_ACCESS = 6;
    private static final long MAX_SAVES_ZIP_BYTES = 256L * 1024 * 1024;
    private static final String GAME_PROCESS_SUFFIX = ":game";
    /** Largest driver package accepted, unpacked. */
    private static final long MAX_DRIVER_BYTES = 256L * 1024 * 1024;
    private static final String PREF_FILE_ACCESS_PROMPTED = "file_access_prompted_v1";

    /** Requests for the four installation sources: REQUEST_SOURCE + row index. */
    private static final int REQUEST_SOURCE = 10;
    private static final int SOURCE_GAME = 0;
    private static final int SOURCE_UPDATE = 1;
    private static final int SOURCE_TLAD = 2;
    private static final int SOURCE_TBOGT = 3;
    private static final String[] SOURCE_LABELS = {
            "Base game (disc image .iso)", "Title Update 8", "The Lost and Damned (optional)",
            "The Ballad of Gay Tony (optional)"};

    private File mDataRoot;
    private RadioGroup mDrivers;
    private TextView mDriverNote;
    private android.widget.ImageButton mPlay;
    private Button mRemove;
    private final List<String> mDriverModes = new ArrayList<>();
    private final Handler mMain = new Handler(Looper.getMainLooper());
    private final java.util.concurrent.ExecutorService mBgExecutor =
            java.util.concurrent.Executors.newFixedThreadPool(2);
    private final java.util.concurrent.atomic.AtomicInteger mCacheStatusGen =
            new java.util.concurrent.atomic.AtomicInteger(0);
    private final List<android.app.Dialog> mTrackedDialogs = new ArrayList<>();
    private final Runnable mInstallProgressTick = this::showInstallProgress;
    private boolean mBusy;
    private InputManager mInputManager;
    private final InputManager.InputDeviceListener mInputListener =
            new InputManager.InputDeviceListener() {
                @Override
                public void onInputDeviceAdded(int deviceId) {
                    refreshGamepadStatus();
                }

                @Override
                public void onInputDeviceRemoved(int deviceId) {
                    refreshGamepadStatus();
                }

                @Override
                public void onInputDeviceChanged(int deviceId) {
                    refreshGamepadStatus();
                }
            };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // The app icon over a running game: some home screens start a second
        // launcher on top of the task instead of bringing it forward. Step
        // aside so the game underneath comes back.
        Intent launch = getIntent();
        if (!isTaskRoot() && launch != null && Intent.ACTION_MAIN.equals(launch.getAction())
                && launch.hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        mDataRoot = HashCityActivity.resolveDataRoot(this);
        setContentView(buildLayout());
        hideSystemBars();
        mPlay.requestFocus();
        final Context appCtx = getApplicationContext();
        mBgExecutor.execute(() -> {
            boolean loaded = Installer.load(appCtx);
            mMain.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                mInstallerReady = loaded;
                refreshInstall();
                maybePromptExistingGameAccess();
            });
        });
        // `am start ... --ez play true` (the development scripts) goes
        // straight into the game with the current driver choice.
        if (savedInstanceState == null && getIntent().getBooleanExtra("play", false)) play(false);
    }

    /**
     * On a fresh com.hashcity install without All Files Access, offer once to
     * grant storage permission so existing /sdcard/gtaiv game files & saves
     * (including legacy LibertyRecomp/game) are detected automatically.
     */
    private void maybePromptExistingGameAccess() {
        if (isFinishing() || isDestroyed()) return;
        if (Installer.hasFileAccess(this)) return;
        if (new File(HashCityActivity.resolveAppDir(mDataRoot), "game").isDirectory()) return;
        android.content.SharedPreferences prefs = perfTestPreferences();
        if (prefs.getBoolean(PREF_FILE_ACCESS_PROMPTED, false)) return;
        prefs.edit().putBoolean(PREF_FILE_ACCESS_PROMPTED, true).apply();
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle("Detect existing game files")
                .setMessage("Grant file access so HashCity can automatically use existing game "
                        + "files and saves in /sdcard/gtaiv without re-installing.")
                .setPositiveButton("Allow access",
                        (d, w) -> Installer.requestFileAccess(this, REQUEST_FILE_ACCESS))
                .setNegativeButton("Later", null)
                .show();
        trackDialog(dialog);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQUEST_FILE_ACCESS || requestCode == 2) {
            mDataRoot = HashCityActivity.resolveDataRoot(this);
            refreshStatus();
            if (mInstallerReady) refreshInstall();
            refreshCacheStatus();
        }
    }

    private void trackDialog(android.app.Dialog dialog) {
        if (dialog == null) return;
        mTrackedDialogs.add(dialog);
        dialog.setOnDismissListener(d -> mTrackedDialogs.remove(dialog));
    }

    @Override
    protected void onResume() {
        super.onResume();
        mDataRoot = HashCityActivity.resolveDataRoot(this);
        refreshDrivers();
        refreshPerfSummary();
        refreshGamepadStatus();
        refreshCacheStatus();
        refreshStatus();
        if (mInstallerReady) refreshInstall();
        refreshCrash();
        if (mInputManager == null) {
            mInputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
        }
        if (mInputManager != null) {
            mInputManager.registerInputDeviceListener(mInputListener, mMain);
        }
        mMain.removeCallbacks(mStopDebugLog);
        mMain.postDelayed(mStopDebugLog, 10000);
    }

    // Only once the game process is gone: a running game keeps recording.
    private final Runnable mStopDebugLog = () -> new Thread(() -> {
        if (!gameProcessRunning()) DebugLog.stopLeftovers(mDataRoot);
    }, "DebugLogStop").start();

    @Override
    protected void onPause() {
        super.onPause();
        mMain.removeCallbacks(mStopDebugLog);
        if (mInputManager != null) {
            mInputManager.unregisterInputDeviceListener(mInputListener);
        }
    }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (level >= TRIM_MEMORY_UI_HIDDEN) {
            mLastProbeSummary = null;
        }
    }

    private boolean gameProcessRunning() {
        ActivityManager manager = (ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
        List<ActivityManager.RunningAppProcessInfo> processes =
                manager != null ? manager.getRunningAppProcesses() : null;
        if (processes == null) return false;
        String game = getPackageName() + GAME_PROCESS_SUFFIX;
        for (ActivityManager.RunningAppProcessInfo info : processes) {
            if (game.equals(info.processName)) return true;
        }
        return false;
    }

    /** Project footer label. */
    private View buildGithubFooter() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER);
        row.setPadding(dp(8), dp(4), dp(8), dp(4));
        TextView name = text("HashCity · Universal Snapdragon Edition", 12, R.color.picker_muted);
        row.addView(name);
        LinearLayout wrapper = new LinearLayout(this);
        wrapper.setGravity(Gravity.CENTER);
        wrapper.addView(row, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        return wrapper;
    }

    @Override
    protected void onDestroy() {
        mMain.removeCallbacksAndMessages(null);
        for (android.app.Dialog d : new ArrayList<>(mTrackedDialogs)) {
            try {
                if (d.isShowing()) d.dismiss();
            } catch (Throwable ignored) {
            }
        }
        mTrackedDialogs.clear();
        mBgExecutor.shutdownNow();
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    // ----------------------------------------------------------------- layout

    private TextView mStatus;
    private TextView mLastLaunch;
    private TextView mPerfSummary;
    private TextView mGamepadStatus;
    private TextView mCacheStatus;
    private Button mPrecompileBtn;
    private Button mToolsBtn;
    private String mLastProbeSummary;
    private boolean mLaunchAfterPrecompile;
    private boolean mLaunchDebugAfterPrecompile;

    private View buildLayout() {
        final int baseHPad = dp(20);
        final int baseVPad = dp(12);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.HORIZONTAL);
        root.setBackgroundColor(color(R.color.picker_bg));
        root.setPadding(baseHPad, baseVPad, baseHPad, baseVPad);
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            int leftInset = 0, topInset = 0, rightInset = 0, bottomInset = 0;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P && insets.getDisplayCutout() != null) {
                android.view.DisplayCutout cutout = insets.getDisplayCutout();
                leftInset = cutout.getSafeInsetLeft();
                topInset = cutout.getSafeInsetTop();
                rightInset = cutout.getSafeInsetRight();
                bottomInset = cutout.getSafeInsetBottom();
            }
            // Extra clearance for flagship rounded display corners (e.g. S24).
            int horizMin = Math.max(baseHPad, dp(16));
            v.setPadding(Math.max(horizMin, leftInset + dp(8)),
                    Math.max(baseVPad, topInset + dp(4)),
                    Math.max(horizMin, rightInset + dp(8)),
                    Math.max(baseVPad, bottomInset + dp(4)));
            return insets;
        });

        // Left: banner, status, Play, FPS profile.
        LinearLayout left = new LinearLayout(this);
        left.setOrientation(LinearLayout.VERTICAL);
        left.setGravity(Gravity.CENTER_HORIZONTAL);
        ImageView banner = new ImageView(this);
        banner.setImageResource(R.drawable.launcher_banner);
        banner.setAdjustViewBounds(true);
        banner.setScaleType(ImageView.ScaleType.FIT_CENTER);
        // Keep vertical footprint compact so Play, Perf Settings and active summary fit without scrolling on 360dp-tall phones.
        banner.setMaxHeight(getResources().getDisplayMetrics().heightPixels / 7);
        left.addView(banner, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView version = text(versionLine(), 12, R.color.picker_muted);
        version.setGravity(Gravity.CENTER);
        left.addView(version, matchWrap(dp(4)));

        mStatus = text("", 14, R.color.picker_text);
        mStatus.setGravity(Gravity.CENTER);
        left.addView(mStatus, matchWrap(dp(6)));

        left.addView(buildCrashCard(), matchWrap(dp(8)));

        mLastLaunch = text("", 12, R.color.picker_error);
        mLastLaunch.setGravity(Gravity.CENTER);
        mLastLaunch.setMaxLines(3);
        mLastLaunch.setEllipsize(android.text.TextUtils.TruncateAt.END);
        left.addView(mLastLaunch, matchWrap(dp(4)));

        // "Play" in the logo's typeface, drawn into play_label.png.
        mPlay = new android.widget.ImageButton(this);
        mPlay.setImageResource(R.drawable.play_label);
        mPlay.setScaleType(ImageView.ScaleType.FIT_CENTER);
        mPlay.setPadding(dp(12), dp(12), dp(12), dp(12));
        mPlay.setBackground(focusBackground(0xFFE6E6E6));
        mPlay.setContentDescription("Play");
        mPlay.setFocusable(true);
        mPlay.setOnClickListener(v -> play(false));
        LinearLayout.LayoutParams playParams = new LinearLayout.LayoutParams(dp(260), dp(52));
        playParams.topMargin = dp(8);
        left.addView(mPlay, playParams);

        LinearLayout actionRow = new LinearLayout(this);
        actionRow.setOrientation(LinearLayout.HORIZONTAL);
        actionRow.setGravity(Gravity.CENTER);
        Button gfxCtrl = button("Graphics & Pad", false);
        gfxCtrl.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        gfxCtrl.setOnClickListener(v -> showGraphicsInputSettings());
        actionRow.addView(gfxCtrl, new LinearLayout.LayoutParams(0, dp(38), 1.05f));
        Button perfTest = button("Perf & FPS", false);
        perfTest.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        perfTest.setOnClickListener(v -> showPerformanceTestSettings());
        LinearLayout.LayoutParams perfParams = new LinearLayout.LayoutParams(0, dp(38), 0.9f);
        perfParams.leftMargin = dp(6);
        actionRow.addView(perfTest, perfParams);
        Button debugPlay = button("Debug", false);
        debugPlay.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        debugPlay.setOnClickListener(v -> play(true));
        LinearLayout.LayoutParams debugParams = new LinearLayout.LayoutParams(0, dp(38), 0.62f);
        debugParams.leftMargin = dp(6);
        actionRow.addView(debugPlay, debugParams);
        LinearLayout.LayoutParams rowParams = new LinearLayout.LayoutParams(dp(310),
                ViewGroup.LayoutParams.WRAP_CONTENT);
        rowParams.topMargin = dp(8);
        left.addView(actionRow, rowParams);

        LinearLayout toolsRow = new LinearLayout(this);
        toolsRow.setOrientation(LinearLayout.HORIZONTAL);
        toolsRow.setGravity(Gravity.CENTER);
        mPrecompileBtn = button("Precompile", false);
        mPrecompileBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        mPrecompileBtn.setOnClickListener(v -> {
            if (mBusy) return;
            if (Installer.running()) {
                toast("The game is being installed.");
                return;
            }
            if (mInstallerReady && !mInstalled) {
                toast("Install the game first (Game panel on the right).");
                return;
            }
            launchPrecompile(false, false, null);
        });
        toolsRow.addView(mPrecompileBtn, new LinearLayout.LayoutParams(0, dp(34), 1.0f));
        mToolsBtn = button("Tools", false);
        mToolsBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        mToolsBtn.setOnClickListener(v -> showToolsDialog());
        LinearLayout.LayoutParams toolsBtnParams = new LinearLayout.LayoutParams(0, dp(34), 0.9f);
        toolsBtnParams.leftMargin = dp(6);
        toolsRow.addView(mToolsBtn, toolsBtnParams);
        LinearLayout.LayoutParams toolsRowParams = new LinearLayout.LayoutParams(dp(310),
                ViewGroup.LayoutParams.WRAP_CONTENT);
        toolsRowParams.topMargin = dp(6);
        left.addView(toolsRow, toolsRowParams);

        mPerfSummary = text("", 11, R.color.picker_muted);
        mPerfSummary.setGravity(Gravity.CENTER);
        mPerfSummary.setClickable(true);
        mPerfSummary.setOnClickListener(v -> showGraphicsInputSettings());
        left.addView(mPerfSummary, matchWrap(dp(6)));

        mGamepadStatus = text("", 11, R.color.picker_muted);
        mGamepadStatus.setGravity(Gravity.CENTER);
        mGamepadStatus.setClickable(true);
        mGamepadStatus.setOnClickListener(v -> showGraphicsInputSettings());
        left.addView(mGamepadStatus, matchWrap(dp(2)));

        mCacheStatus = text("", 11, R.color.picker_muted);
        mCacheStatus.setGravity(Gravity.CENTER);
        mCacheStatus.setSingleLine(true);
        mCacheStatus.setEllipsize(android.text.TextUtils.TruncateAt.END);
        mCacheStatus.setClickable(true);
        mCacheStatus.setOnClickListener(v -> mPrecompileBtn.performClick());
        left.addView(mCacheStatus, matchWrap(dp(2)));

        TextView hint = text("A: select   B: back   Start: play", 11, R.color.picker_muted);
        hint.setGravity(Gravity.CENTER);
        left.addView(hint, matchWrap(dp(6)));

        left.addView(buildGithubFooter(), matchWrap(dp(6)));

        ScrollView leftScroll = new ScrollView(this);
        leftScroll.addView(left);
        // Focusing Play scrolls the column down to it; start at the banner.
        leftScroll.post(() -> leftScroll.scrollTo(0, 0));
        root.addView(leftScroll, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.MATCH_PARENT, 1.15f));

        // Right: driver choice.
        LinearLayout right = new LinearLayout(this);
        right.setOrientation(LinearLayout.VERTICAL);
        right.setPadding(dp(14), dp(10), dp(14), dp(10));
        right.setBackground(rounded(color(R.color.picker_card), dp(10)));

        TextView title = text("Vulkan driver", 17, R.color.picker_text);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        right.addView(title);
        right.addView(text("Applied the next time you press Play.", 12, R.color.picker_muted),
                matchWrap(dp(2)));

        mDrivers = new RadioGroup(this);
        mDrivers.setOnCheckedChangeListener((group, id) -> onDriverChecked(id));
        right.addView(mDrivers, matchWrap(dp(6)));

        mDriverNote = text("", 12, R.color.picker_muted);
        right.addView(mDriverNote, matchWrap(dp(4)));

        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        Button testDriver = button("Test driver", false);
        testDriver.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        testDriver.setOnClickListener(v -> testSelectedDriver());
        actions.addView(testDriver, new LinearLayout.LayoutParams(0, dp(42), 1f));
        Button importZip = button("Import .zip", false);
        importZip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        importZip.setOnClickListener(v -> pickDriverZip());
        LinearLayout.LayoutParams importParams = new LinearLayout.LayoutParams(0, dp(42), 1f);
        importParams.leftMargin = dp(8);
        actions.addView(importZip, importParams);
        mRemove = button("Remove", false);
        mRemove.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        mRemove.setOnClickListener(v -> removeSelectedDriver());
        LinearLayout.LayoutParams removeParams = new LinearLayout.LayoutParams(dp(86), dp(42));
        removeParams.leftMargin = dp(8);
        actions.addView(mRemove, removeParams);
        right.addView(actions, matchWrap(dp(10)));

        right.addView(text("Turnip packages for AdrenoTools (a zip with a .so and meta.json) "
                + "work here. The game needs Vulkan 1.2; if a driver cannot start, the game "
                + "falls back to the device's own driver.", 11, R.color.picker_muted),
                matchWrap(dp(8)));

        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        column.addView(buildInstallCard());
        column.addView(right, matchWrap(dp(12)));
        ScrollView rightScroll = new ScrollView(this);
        mRightScroll = rightScroll;
        rightScroll.addView(column);
        LinearLayout.LayoutParams rightParams = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.MATCH_PARENT, 1f);
        rightParams.leftMargin = dp(16);
        root.addView(rightScroll, rightParams);
        refreshPerfSummary();
        refreshGamepadStatus();
        return root;
    }

    private String versionLine() {
        String version = "?";
        try {
            PackageInfo info = getPackageManager().getPackageInfo(getPackageName(), 0);
            version = info.versionName;
        } catch (Exception ignored) {
        }
        String soc = Build.VERSION.SDK_INT >= 31 ? Build.SOC_MODEL : null;
        String gpu = readFirstLine(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
        String cpuInfo = readCpuSummary();
        int maxHz = Math.round(detectPeakRefreshRate());
        return "v" + version + "  ·  " + Build.MODEL
                + (soc != null && !soc.isEmpty() && !"unknown".equals(soc) ? "  ·  " + soc : "")
                + (gpu != null ? "  ·  " + gpu : "")
                + (cpuInfo != null ? "  ·  " + cpuInfo : "")
                + (maxHz > 0 ? "  ·  " + maxHz + "Hz" : "");
    }

    @SuppressWarnings("deprecation")
    private float detectPeakRefreshRate() {
        float max = 60.0f;
        try {
            android.view.Display display = Build.VERSION.SDK_INT >= 30
                    ? getDisplay()
                    : getWindowManager().getDefaultDisplay();
            if (display != null) {
                for (android.view.Display.Mode mode : display.getSupportedModes()) {
                    if (mode.getRefreshRate() > max) max = mode.getRefreshRate();
                }
            }
        } catch (Throwable ignored) {
        }
        return max;
    }

    private static String readCpuSummary() {
        int total = 0;
        long minFreq = Long.MAX_VALUE;
        java.util.List<Long> freqs = new java.util.ArrayList<>();
        for (int cpu = 0; cpu < 16; ++cpu) {
            String line = readFirstLine(new File(
                    "/sys/devices/system/cpu/cpu" + cpu + "/cpufreq/cpuinfo_max_freq"));
            if (line == null) continue;
            try {
                long f = Long.parseLong(line);
                if (f <= 0) continue;
                freqs.add(f);
                if (f < minFreq) minFreq = f;
                ++total;
            } catch (NumberFormatException ignored) {
            }
        }
        if (total == 0) return null;
        int big = 0;
        for (long f : freqs) if (f > minFreq) ++big;
        return big > 0 ? (big + "+" + (total - big) + " cores") : (total + " cores");
    }

    // ------------------------------------------------------------- game state

    private void refreshStatus() {
        File game = new File(HashCityActivity.resolveAppDir(mDataRoot), "game");
        String[] installed = game.list();
        // The installer's own check once it is loaded; before that, a quick look.
        boolean installedNow = mInstallerReady ? mInstalled
                : installed != null && installed.length > 0;
        if (installedNow) {
            mStatus.setText("Game installed. Press Play.");
        } else {
            File[] sources = new File(mDataRoot, "install").listFiles();
            boolean disc = false;
            boolean update = false;
            for (File file : sources != null ? sources : new File[0]) {
                if (!file.isFile() || file.getName().startsWith(".")) continue;
                if (file.getName().toLowerCase(Locale.ROOT).endsWith(".iso")) disc = true;
                else update = true;
            }
            if (disc && update) {
                mStatus.setText("Game files found in install/. Press Install on the right.");
            } else {
                mStatus.setText("Game not installed. Choose the disc image and Title Update 8 "
                        + "on the right and press Install.");
            }
        }
        String result = null;
        File report = new File(mDataRoot, "last_launch.txt");
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(report), StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null) {
                if (line.startsWith("result: cannot start: ")) {
                    result = line.substring("result: cannot start: ".length());
                }
            }
        } catch (IOException ignored) {
        }
        mLastLaunch.setText(result != null ? "Last launch failed: " + result : "");
        mLastLaunch.setVisibility(result != null ? View.VISIBLE : View.GONE);
    }

    // ---------------------------------------------------------------- crashes

    private LinearLayout mCrashCard;
    private TextView mCrashText;
    private CrashReports.Report mCrash;

    /** A red card that says where the last crash report was saved, with Share. */
    private View buildCrashCard() {
        mCrashCard = new LinearLayout(this);
        mCrashCard.setOrientation(LinearLayout.VERTICAL);
        mCrashCard.setPadding(dp(14), dp(10), dp(14), dp(10));
        android.graphics.drawable.GradientDrawable background = rounded(0x33FF5A5A, dp(10));
        background.setStroke(dp(2), 0xFFFF5A5A);
        mCrashCard.setBackground(background);
        TextView title = text("The game crashed - a crash report was saved", 15,
                R.color.picker_text);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        mCrashCard.addView(title);
        mCrashText = text("", 12, R.color.picker_muted);
        mCrashCard.addView(mCrashText, matchWrap(dp(4)));
        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        Button share = button("Share report", false);
        share.setOnClickListener(v -> shareCrash());
        actions.addView(share, new LinearLayout.LayoutParams(0, dp(44), 1f));
        Button dismiss = button("Dismiss", false);
        dismiss.setOnClickListener(v -> {
            if (mCrash != null) CrashReports.dismiss(this, mCrash);
            mCrash = null;
            mCrashCard.setVisibility(View.GONE);
        });
        LinearLayout.LayoutParams dismissParams = new LinearLayout.LayoutParams(dp(110), dp(44));
        dismissParams.leftMargin = dp(10);
        actions.addView(dismiss, dismissParams);
        mCrashCard.addView(actions, matchWrap(dp(8)));
        mCrashCard.setVisibility(View.GONE);
        return mCrashCard;
    }

    private void refreshCrash() {
        new Thread(() -> {
            CrashReports.Report report = CrashReports.collect(this, mDataRoot);
            mMain.post(() -> {
                mCrash = report;
                if (report == null) {
                    mCrashCard.setVisibility(View.GONE);
                    return;
                }
                mCrashText.setText(report.headline + "\n\nSaved to Android/data/" + getPackageName()
                        + "/files/crash_reports/" + report.file.getName()
                        + "\nPlease share it when reporting issues, "
                        + "or press Share report to send it from here.");
                mCrashCard.setVisibility(View.VISIBLE);
            });
        }, "CrashReports").start();
    }

    private void shareCrash() {
        if (mCrash == null) return;
        String text = mCrash.text;
        if (text.length() > 100000) text = text.substring(0, 100000) + "\n... (truncated)";
        Intent send = new Intent(Intent.ACTION_SEND);
        send.setType("text/plain");
        send.putExtra(Intent.EXTRA_SUBJECT, "HashCity crash report: " + mCrash.headline);
        send.putExtra(Intent.EXTRA_TEXT, text);
        try {
            startActivity(Intent.createChooser(send, "Share crash report"));
        } catch (Exception e) {
            toast("No app to share with. The report is in " + mCrash.file.getAbsolutePath());
        }
    }

    // ----------------------------------------------------------- installation

    private boolean mInstallerReady;
    private boolean mInstalled;
    private boolean mExpanded;
    private final String[] mSources = new String[SOURCE_LABELS.length];
    private final TextView[] mSourceValues = new TextView[SOURCE_LABELS.length];
    private Installer.Inspection mInspection;
    private boolean mInspecting;
    private TextView mInstallTitle;
    private TextView mInstallNote;
    private TextView mInspectionText;
    private LinearLayout mInstallBody;
    private LinearLayout mSourceRows;
    private ScrollView mRightScroll;
    private Button mExpand;
    private Button mInstall;
    private Button mCancelInstall;
    private ProgressBar mProgress;
    private TextView mProgressText;

    private View buildInstallCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(16), dp(12), dp(16), dp(12));
        card.setBackground(rounded(color(R.color.picker_card), dp(10)));

        mInstallTitle = text("Game", 18, R.color.picker_text);
        mInstallTitle.setTypeface(Typeface.DEFAULT_BOLD);
        card.addView(mInstallTitle);
        mInstallNote = text("Checking the installation...", 12, R.color.picker_muted);
        card.addView(mInstallNote, matchWrap(dp(2)));

        mExpand = button("Reinstall or add episodes", false);
        mExpand.setOnClickListener(v -> {
            mExpanded = true;
            refreshInstall();
        });
        card.addView(mExpand, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(48)));
        ((LinearLayout.LayoutParams) mExpand.getLayoutParams()).topMargin = dp(10);

        mInstallBody = new LinearLayout(this);
        mInstallBody.setOrientation(LinearLayout.VERTICAL);
        mSourceRows = new LinearLayout(this);
        mSourceRows.setOrientation(LinearLayout.VERTICAL);
        mInstallBody.addView(mSourceRows, matchWrap(0));
        for (int i = 0; i < SOURCE_LABELS.length; ++i) {
            final int index = i;
            TextView label = text(SOURCE_LABELS[i], 14, R.color.picker_text);
            mSourceRows.addView(label, matchWrap(dp(12)));
            mSourceValues[i] = text("Not selected", 12, R.color.picker_muted);
            mSourceRows.addView(mSourceValues[i], matchWrap(dp(2)));
            if (i == SOURCE_GAME) {
                mInspectionText = text("", 12, R.color.picker_muted);
                mSourceRows.addView(mInspectionText, matchWrap(dp(2)));
            }
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            Button choose = button("Choose file...", false);
            choose.setOnClickListener(v -> chooseSource(index));
            row.addView(choose, new LinearLayout.LayoutParams(0, dp(44), 1f));
            Button clear = button("Clear", false);
            clear.setOnClickListener(v -> setSource(index, null));
            LinearLayout.LayoutParams clearParams = new LinearLayout.LayoutParams(dp(100), dp(44));
            clearParams.leftMargin = dp(10);
            row.addView(clear, clearParams);
            mSourceRows.addView(row, matchWrap(dp(6)));
        }

        mProgress = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        mProgress.setMax(1000);
        mInstallBody.addView(mProgress, matchWrap(dp(14)));
        mProgressText = text("", 12, R.color.picker_muted);
        mInstallBody.addView(mProgressText, matchWrap(dp(2)));

        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        mInstall = button("Install", true);
        mInstall.setOnClickListener(v -> startInstall());
        actions.addView(mInstall, new LinearLayout.LayoutParams(0, dp(52), 1f));
        mCancelInstall = button("Cancel", false);
        mCancelInstall.setOnClickListener(v -> {
            Installer.cancel();
            mProgressText.setText("Cancelling...");
        });
        LinearLayout.LayoutParams cancelParams = new LinearLayout.LayoutParams(dp(120), dp(52));
        cancelParams.leftMargin = dp(10);
        actions.addView(mCancelInstall, cancelParams);
        mInstallBody.addView(actions, matchWrap(dp(12)));

        mInstallBody.addView(text("Files can be picked anywhere on the device storage or an "
                + "SD card (the app asks for file access once). Alternatively copy them into "
                + mDataRoot.getAbsolutePath() + "/install/ - they are picked up "
                + "automatically.", 12, R.color.picker_muted), matchWrap(dp(10)));
        card.addView(mInstallBody, matchWrap(0));
        return card;
    }

    /** Re-reads the installation state and the install/ folder, then redraws. */
    private void refreshInstall() {
        if (!mInstallerReady) {
            mInstallTitle.setText("Game");
            mInstallNote.setText(Installer.loadError() == null ? "Checking the installation..."
                    : "The installer is unavailable (" + Installer.loadError() + "). The game "
                    + "installs itself on Play from the install/ folder.");
            mExpand.setVisibility(View.GONE);
            mInstallBody.setVisibility(View.GONE);
            return;
        }
        if (Installer.running()) {
            showInstallProgress();
            return;
        }
        new Thread(() -> {
            String reason = Installer.installState(mDataRoot);
            mMain.post(() -> {
                mInstalled = reason == null;
                preselectFromInstallFolder();
                updateInstallViews(reason);
                refreshStatus();
                refreshCacheStatus();
            });
        }, "InstallState").start();
    }

    private void updateInstallViews(String reason) {
        boolean running = Installer.running();
        mInstallTitle.setText(mInstalled ? "Game installed" : "Install the game");
        mInstallNote.setText(mInstalled
                ? "GTA IV with Title Update 8 is installed and ready."
                : "You need your own USA disc image and Title Update 8 (0.0.8.5)."
                        + (reason != null && !reason.equals("not installed")
                        && new File(Installer.installRoot(mDataRoot), "game").exists()
                        ? "\nCurrent installation: " + reason : ""));
        boolean showBody = !mInstalled || mExpanded || running;
        mExpand.setVisibility(showBody ? View.GONE : View.VISIBLE);
        mInstallBody.setVisibility(showBody ? View.VISIBLE : View.GONE);
        for (int i = 0; i < SOURCE_LABELS.length; ++i) {
            mSourceValues[i].setText(mSources[i] != null ? mSources[i] : "Not selected");
        }
        if (mInspecting) {
            mInspectionText.setText("Checking the disc image...");
            mInspectionText.setTextColor(0xFFFFC840);
        } else if (mInspection != null && mSources[SOURCE_GAME] != null) {
            mInspectionText.setText(mInspection.summary);
            mInspectionText.setTextColor(mInspection.supported ? 0xFF5AE673 : 0xFFFF5A5A);
        } else {
            mInspectionText.setText("");
        }
        boolean gameReady = mSources[SOURCE_GAME] != null && mInspection != null
                && mInspection.supported && mSources[SOURCE_UPDATE] != null;
        boolean episodesOnly = mInstalled && mSources[SOURCE_GAME] == null
                && mSources[SOURCE_UPDATE] == null
                && (mSources[SOURCE_TLAD] != null || mSources[SOURCE_TBOGT] != null);
        boolean canInstall = !running && !mInspecting && (gameReady || episodesOnly);
        mInstall.setEnabled(canInstall);
        mInstall.setAlpha(canInstall ? 1f : 0.4f);
        mInstall.setText(episodesOnly ? "Install episodes" : "Install");
        mCancelInstall.setVisibility(running ? View.VISIBLE : View.GONE);
        mSourceRows.setVisibility(running ? View.GONE : View.VISIBLE);
        mInstall.setVisibility(running ? View.GONE : View.VISIBLE);
        mProgress.setVisibility(running ? View.VISIBLE : View.GONE);
        if (!running) mProgressText.setText("");
        mPlay.setAlpha(mInstalled && !running ? 1f : 0.5f);
    }

    /** Sources found in files/install/ fill empty rows: the first .iso and the largest other file. */
    private void preselectFromInstallFolder() {
        if (mSources[SOURCE_GAME] != null || mSources[SOURCE_UPDATE] != null) return;
        File[] files = new File(mDataRoot, "install").listFiles();
        if (files == null) return;
        File disc = null;
        File update = null;
        for (File file : files) {
            if (!file.isFile() || file.getName().startsWith(".")) continue;
            if (file.getName().toLowerCase(Locale.ROOT).endsWith(".iso")) {
                if (disc == null) disc = file;
            } else if (update == null || file.length() > update.length()) {
                update = file;
            }
        }
        if (disc == null && update == null) return;
        if (update != null) mSources[SOURCE_UPDATE] = update.getAbsolutePath();
        if (disc != null) setSource(SOURCE_GAME, disc.getAbsolutePath());
    }

    private void setSource(int index, String path) {
        mSources[index] = path;
        if (index == SOURCE_GAME) {
            mInspection = null;
            if (path != null) {
                mInspecting = true;
                new Thread(() -> {
                    Installer.Inspection inspection = Installer.inspect(path);
                    mMain.post(() -> {
                        if (path.equals(mSources[SOURCE_GAME])) {
                            mInspection = inspection;
                            mInspecting = false;
                            updateInstallViews(null);
                        }
                    });
                }, "InspectSource").start();
            } else {
                mInspecting = false;
            }
        }
        updateInstallViews(null);
    }

    @SuppressWarnings("deprecation")
    private void chooseSource(int index) {
        if (!Installer.hasFileAccess(this)) {
            trackDialog(new AlertDialog.Builder(this)
                    .setTitle("Allow file access")
                    .setMessage("To read the game files from anywhere on this device, HashCity "
                            + "needs access to all files. Android opens the setting "
                            + "next; enable it and come back.\n\nWithout it, copy the files into "
                            + "Android/data/" + getPackageName() + "/files/install/ instead.")
                    .setPositiveButton("Open setting", (d, w) -> Installer.requestFileAccess(this, REQUEST_FILE_ACCESS))
                    .setNegativeButton("Cancel", null)
                    .show());
            return;
        }
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        try {
            startActivityForResult(intent, REQUEST_SOURCE + index);
        } catch (Exception e) {
            toast("No file picker is available on this device.");
        }
    }

    private void onSourcePicked(int index, Uri uri) {
        String path = Installer.pathFromUri(this, uri);
        if (path == null) {
            toast("This file has no path on the device (cloud storage?). Pick it from the "
                    + "device storage or an SD card.");
            return;
        }
        if (!new File(path).canRead()) {
            toast("Cannot read " + path + ". Check that file access is allowed.");
            return;
        }
        setSource(index, path);
    }

    private void startInstall() {
        boolean episodesOnly = mSources[SOURCE_GAME] == null;
        if (!Installer.start(mSources[SOURCE_GAME], mSources[SOURCE_UPDATE], mSources[SOURCE_TLAD],
                mSources[SOURCE_TBOGT], mDataRoot)) {
            toast("An installation is already running.");
            return;
        }
        Log.i(TAG, "installation started" + (episodesOnly ? " (episodes only)" : ""));
        showInstallProgress();
        mRightScroll.post(() -> mRightScroll.smoothScrollTo(0, 0));
        mCancelInstall.requestFocus();
    }

    private void showInstallProgress() {
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        updateInstallViews(null);
        mInstallTitle.setText("Installing...");
        mInstallNote.setText("Keep the app open. This takes several minutes.");
        long[] progress = Installer.progress();
        long copied = progress[0];
        long total = progress[1];
        mProgress.setProgress(total > 0 ? (int) Math.min(1000, copied * 1000 / total) : 0);
        mProgressText.setText(total > 0
                ? String.format(Locale.ROOT, "%.1f of %.1f GB (%d%%)", copied / 1e9, total / 1e9,
                copied * 100 / total)
                : "Checking the sources...");
        mStatus.setText(total > 0
                ? String.format(Locale.ROOT, "Installing the game... %d%%", copied * 100 / total)
                : "Installing the game...");
        if (Installer.running()) {
            mMain.removeCallbacks(mInstallProgressTick);
            mMain.postDelayed(mInstallProgressTick, 300);
            return;
        }
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        String result = Installer.takeResult();
        if (result != null && result.isEmpty()) {
            toast("Installation complete. Press Play.");
            Arrays.fill(mSources, null);
            mInspection = null;
            mExpanded = false;
            refreshInstall();
            mPlay.requestFocus();
        } else {
            if (result != null && !isFinishing() && !isDestroyed()) {
                trackDialog(new AlertDialog.Builder(this)
                        .setTitle("Installation failed")
                        .setMessage(result)
                        .setPositiveButton("OK", null)
                        .show());
            }
            refreshInstall();
        }
    }

    // ---------------------------------------------------------------- drivers

    private File customRoot() {
        return new File(mDataRoot, "drivers");
    }

    private void refreshDrivers() {
        String current = currentDriverMode();
        mDrivers.setOnCheckedChangeListener(null);
        mDrivers.clearCheck();
        mDrivers.removeAllViews();
        mDriverModes.clear();
        int adrenoGen = HashCityActivity.detectAdrenoGen(
                readFirstLine(new File("/sys/class/kgsl/kgsl-3d0/gpu_model")));
        addDriver(DriverBridge.TURNIP, "Turnip 26.3.0-R6 (bundled)",
                adrenoGen >= 8
                        ? "Adreno 8xx auto-uses System driver"
                        : adrenoGen >= 6
                                ? "Recommended for Adreno 6xx/7xx (sysmem)"
                        : "Recommended for Adreno 6xx/7xx");
        addDriver(DriverBridge.SYSTEM, "System driver",
                adrenoGen >= 7
                        ? "Device Qualcomm Vulkan 1.3 driver (low overhead fallback)"
                        : "The device's own Vulkan driver (needs Vulkan 1.2)");
        File[] packages = customRoot().listFiles();
        if (packages != null) {
            Arrays.sort(packages);
            for (File dir : packages) {
                if (!dir.isDirectory() || dir.getName().startsWith(".") || !hasLibrary(dir)) continue;
                JSONObject meta = readMeta(dir);
                String name = meta != null ? meta.optString("name", dir.getName()) : dir.getName();
                String details = meta == null ? "Imported driver" : join(
                        meta.optString("description"), meta.optString("driverVersion"),
                        meta.optString("author").isEmpty() ? "" : "by " + meta.optString("author"));
                addDriver(DriverBridge.CUSTOM_PREFIX + dir.getName(), name,
                        details.isEmpty() ? "Imported driver" : details);
            }
        }
        int index = mDriverModes.indexOf(current);
        if (index < 0) index = 0;
        mDrivers.check(index + 1);
        mDrivers.setOnCheckedChangeListener((group, id) -> onDriverChecked(id));
        updateDriverNote(index);
    }

    private void addDriver(String mode, String name, String details) {
        mDriverModes.add(mode);
        RadioButton button = new RadioButton(this);
        button.setId(mDriverModes.size());
        if (details.length() > 80) details = details.substring(0, 77).trim() + "...";
        android.text.SpannableStringBuilder label = new android.text.SpannableStringBuilder(name);
        label.append('\n');
        int start = label.length();
        label.append(details);
        label.setSpan(new android.text.style.RelativeSizeSpan(0.8f), start, label.length(), 0);
        label.setSpan(new android.text.style.ForegroundColorSpan(color(R.color.picker_muted)),
                start, label.length(), 0);
        button.setText(label);
        button.setTextColor(color(R.color.picker_text));
        button.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        button.setPadding(dp(6), dp(8), dp(6), dp(8));
        button.setBackground(focusBackground(Color.TRANSPARENT));
        mDrivers.addView(button, new RadioGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private void onDriverChecked(int id) {
        int index = id - 1;
        if (index < 0 || index >= mDriverModes.size()) return;
        mLastProbeSummary = null;
        writeDriverMode(mDriverModes.get(index));
        updateDriverNote(index);
        refreshCacheStatus();
    }

    private void updateDriverNote(int index) {
        String mode = index >= 0 && index < mDriverModes.size() ? mDriverModes.get(index) : "";
        boolean custom = mode.startsWith(DriverBridge.CUSTOM_PREFIX);
        mRemove.setEnabled(custom);
        mRemove.setAlpha(custom ? 1f : 0.4f);
        mDriverNote.setText(mLastProbeSummary != null
                ? "driver.txt: " + mode + "\n" + mLastProbeSummary
                : "driver.txt: " + mode);
    }

    @SuppressWarnings("deprecation")
    private void testSelectedDriver() {
        Intent probe = new Intent(this, DriverProbeActivity.class);
        probe.putExtra(HashCityActivity.EXTRA_TURNIP_MODE,
                perfTestPreferences().getString(PERF_TURNIP_MODE, "auto"));
        mDriverNote.setText("Testing Vulkan driver...");
        try {
            startActivityForResult(probe, REQUEST_DRIVER_PROBE);
        } catch (Exception e) {
            mLastProbeSummary = "Probe failed: " + e.getMessage();
            refreshDrivers();
        }
    }

    private String currentDriverMode() {
        String line = readFirstLine(new File(mDataRoot, "driver.txt"));
        if (line == null) return DriverBridge.TURNIP;
        String lower = line.toLowerCase(Locale.ROOT);
        if (lower.equals(DriverBridge.SYSTEM)) return DriverBridge.SYSTEM;
        if (lower.startsWith(DriverBridge.CUSTOM_PREFIX)) {
            return DriverBridge.CUSTOM_PREFIX + line.substring(DriverBridge.CUSTOM_PREFIX.length()).trim();
        }
        return DriverBridge.TURNIP;
    }

    private void writeDriverMode(String mode) {
        try (OutputStream out = new FileOutputStream(new File(mDataRoot, "driver.txt"))) {
            out.write((mode + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.e(TAG, "writing driver.txt failed", e);
            toast("Could not save the driver choice: " + e.getMessage());
        }
    }

    private void removeSelectedDriver() {
        int index = mDrivers.getCheckedRadioButtonId() - 1;
        if (index < 0 || index >= mDriverModes.size()) return;
        String mode = mDriverModes.get(index);
        if (!mode.startsWith(DriverBridge.CUSTOM_PREFIX)) return;
        File dir = new File(customRoot(), mode.substring(DriverBridge.CUSTOM_PREFIX.length()));
        deleteRecursively(dir);
        writeDriverMode(DriverBridge.TURNIP);
        refreshDrivers();
        toast("Driver removed. Using the bundled Turnip.");
    }

    @SuppressWarnings("deprecation")
    private void pickDriverZip() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.putExtra(Intent.EXTRA_MIME_TYPES, new String[] {
                "application/zip", "application/x-zip-compressed", "application/octet-stream"});
        try {
            startActivityForResult(intent, REQUEST_DRIVER_ZIP);
        } catch (Exception e) {
            toast("No file picker is available on this device.");
        }
    }

    @Override
    @SuppressWarnings("deprecation")
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQUEST_PRECOMPILE) {
            boolean launchAfter = mLaunchAfterPrecompile;
            boolean launchDebug = mLaunchDebugAfterPrecompile;
            mLaunchAfterPrecompile = false;
            mLaunchDebugAfterPrecompile = false;
            refreshCacheStatus();
            if (resultCode == RESULT_OK) {
                if (data != null) {
                    String summary = data.getStringExtra(PrecompileActivity.EXTRA_SUMMARY);
                    if (summary != null && !summary.isEmpty()) toast(summary);
                }
                if (launchAfter) {
                    startHashCityActivity(launchDebug);
                }
            } else if (data != null) {
                String error = data.getStringExtra(PrecompileActivity.EXTRA_ERROR);
                if (error != null && !error.isEmpty()) toast(error);
            }
            return;
        }
        if (requestCode == REQUEST_BACKUP_SAVES) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                runBackupSaves(data.getData());
            }
            return;
        }
        if (requestCode == REQUEST_RESTORE_SAVES) {
            if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                runRestoreSaves(data.getData());
            }
            return;
        }
        if (requestCode == REQUEST_DRIVER_PROBE) {
            if (data != null) {
                String statusJson = data.getStringExtra(DriverProbeActivity.EXTRA_PROBE_STATUS);
                String reason = data.getStringExtra(DriverProbeActivity.EXTRA_PROBE_REASON);
                mLastProbeSummary = formatProbeResult(statusJson, reason);
            } else {
                mLastProbeSummary = "Probe cancelled";
            }
            refreshDrivers();
            if (mLastProbeSummary != null) toast(mLastProbeSummary);
            return;
        }
        if (requestCode >= REQUEST_SOURCE && requestCode < REQUEST_SOURCE + SOURCE_LABELS.length) {
            if (resultCode == RESULT_OK && data != null) {
                onSourcePicked(requestCode - REQUEST_SOURCE, data.getData());
            }
            return;
        }
        if (requestCode != REQUEST_DRIVER_ZIP || resultCode != RESULT_OK || data == null
                || data.getData() == null) {
            return;
        }
        Uri uri = data.getData();
        setBusy(true);
        new Thread(() -> {
            String message;
            String mode = null;
            try {
                mode = importDriver(uri);
                message = "Driver imported and selected.";
            } catch (IOException | RuntimeException e) {
                Log.e(TAG, "driver import failed", e);
                message = "Import failed: " + e.getMessage();
            }
            final String finalMessage = message;
            final String finalMode = mode;
            mMain.post(() -> {
                setBusy(false);
                if (finalMode != null) writeDriverMode(finalMode);
                refreshDrivers();
                toast(finalMessage);
            });
        }, "DriverImport").start();
    }

    /** Unpacks a driver zip into files/drivers/NAME/ and returns "custom:NAME". */
    private String importDriver(Uri uri) throws IOException {
        File staging = new File(customRoot(), ".import");
        deleteRecursively(staging);
        if (!staging.mkdirs()) throw new IOException("cannot create " + staging);
        long total = 0;
        List<String> libraries = new ArrayList<>();
        try (InputStream raw = getContentResolver().openInputStream(uri)) {
            if (raw == null) throw new IOException("the file could not be opened");
            try (ZipInputStream zip = new ZipInputStream(raw)) {
                ZipEntry entry;
                byte[] buffer = new byte[1 << 16];
                while ((entry = zip.getNextEntry()) != null) {
                    if (entry.isDirectory()) continue;
                    // Packages keep their files at the root or in one folder;
                    // only the file names matter.
                    String name = entry.getName().replace('\\', '/');
                    name = name.substring(name.lastIndexOf('/') + 1);
                    if (name.isEmpty() || name.startsWith(".") || name.equals("..")) continue;
                    File out = new File(staging, name);
                    try (OutputStream output = new FileOutputStream(out)) {
                        int read;
                        while ((read = zip.read(buffer)) > 0) {
                            total += read;
                            if (total > MAX_DRIVER_BYTES) throw new IOException("the zip is too large");
                            output.write(buffer, 0, read);
                        }
                    }
                    if (name.endsWith(".so")) libraries.add(name);
                }
            }
        } catch (IOException | RuntimeException e) {
            deleteRecursively(staging);
            throw e;
        }
        if (libraries.isEmpty()) {
            deleteRecursively(staging);
            throw new IOException("no driver library (.so) in the zip");
        }
        JSONObject meta = readMeta(staging);
        String library = meta != null ? meta.optString("libraryName", "") : "";
        if (!library.isEmpty() && !new File(staging, library).isFile()) {
            deleteRecursively(staging);
            throw new IOException("meta.json names " + library + ", which is not in the zip");
        }
        if (library.isEmpty() && libraries.size() != 1) {
            deleteRecursively(staging);
            throw new IOException("several .so files and no meta.json saying which is the driver");
        }
        String base = meta != null && !meta.optString("name").isEmpty()
                ? meta.optString("name") : displayName(uri);
        String name = sanitize(base);
        File target = new File(customRoot(), name);
        deleteRecursively(target);
        if (!staging.renameTo(target)) {
            deleteRecursively(staging);
            throw new IOException("cannot move the driver into place");
        }
        Log.i(TAG, "imported driver " + name + " (" + total + " bytes)");
        return DriverBridge.CUSTOM_PREFIX + name;
    }

    private String displayName(Uri uri) {
        String name = null;
        try (Cursor cursor = getContentResolver().query(uri,
                new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) name = cursor.getString(0);
        } catch (RuntimeException ignored) {
        }
        if (name == null) name = "driver";
        if (name.toLowerCase(Locale.ROOT).endsWith(".zip")) name = name.substring(0, name.length() - 4);
        return name;
    }

    private static String sanitize(String name) {
        String clean = name.trim().replaceAll("[^A-Za-z0-9._-]+", "_").replaceAll("^[._]+", "");
        if (clean.length() > 48) clean = clean.substring(0, 48);
        return clean.isEmpty() ? "driver" : clean;
    }

    private static boolean hasLibrary(File dir) {
        String[] names = dir.list();
        if (names == null) return false;
        for (String name : names) if (name.endsWith(".so")) return true;
        return false;
    }

    private static JSONObject readMeta(File dir) {
        File meta = new File(dir, "meta.json");
        if (!meta.isFile()) return null;
        try (InputStream in = new FileInputStream(meta)) {
            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            byte[] buffer = new byte[4096];
            int read;
            while ((read = in.read(buffer)) > 0) bytes.write(buffer, 0, read);
            return new JSONObject(bytes.toString("UTF-8").replace("﻿", ""));
        } catch (Exception e) {
            return null;
        }
    }

    // ------------------------------------------------------------------- play

    // Performance & FPS settings, kept by the launcher and passed to the game
    // as arguments when it starts (HashCityActivity.applyPerformanceTestArguments).
    private static String formatProbeResult(String statusJson, String reason) {
        if (reason != null && !reason.isEmpty()) {
            return "Failed: " + reason.replace('\n', ' ');
        }
        if (statusJson == null) return "Driver probe returned empty status";
        try {
            JSONObject root = new JSONObject(statusJson);
            org.json.JSONArray devices = root.optJSONArray("devices");
            if (devices != null && devices.length() > 0) {
                JSONObject dev = devices.getJSONObject(0);
                long api = dev.optLong("api_version", 0);
                String vk = (api >> 22) + "." + ((api >> 12) & 0x3FF) + "." + (api & 0xFFF);
                String devName = dev.optString("name", "GPU");
                String info = dev.optString("driver_info", "").split("\n")[0];
                return "Verified: " + devName + " · Vulkan " + vk
                        + (info.isEmpty() ? "" : " (" + info + ")");
            }
            return "Verified OK (" + root.optString("mode", "unknown") + ")";
        } catch (Exception e) {
            return "Verified OK";
        }
    }

    private static final String PERF_PREFERENCES = "hashcity_prefs";
    private static final String PERF_SHADOWS_OFF = "sun_shadows_off";
    private static final String PERF_HALF_DRAW_DISTANCE = "half_draw_distance";
    private static final String PERF_GPU_TURBO = "gpu_turbo";
    private static final String PERF_SUSTAINED = "sustained_performance";
    private static final String PERF_THERMAL_GUARD = "thermal_guard";
    private static final String PERF_SAFE_MODE = "safe_mode";
    private static final String PERF_WATER_REFLECTIONS = "water_reflection_interval";
    private static final String PERF_OTHER_REFLECTIONS = "other_reflection_interval";
    private static final String PERF_FPS_TARGET = "fps_target";
    private static final String PERF_TURNIP_MODE = "turnip_mode";
    private static final String PERF_PIN_HOT_THREADS = "pin_hot_threads";
    private static final String PERF_SURFACE_RES = "surface_res";
    private static final String PERF_HIGH_FPS_FIXES = "high_fps_fixes";
    private static final String PERF_FPS_GUARD = "fps_guard";
    private static final String PERF_DENSITY_SCALE = "density_scale";
    private static final String PERF_STRETCH_FULLSCREEN = "gfx_stretch_fullscreen";
    private static final String PERF_AA_MODE = "gfx_aa";
    private static final String PERF_ANISO = "gfx_aniso";
    private static final String PERF_UPSCALER = "gfx_upscaler";
    private static final String PERF_DISABLE_DOF = "gfx_disable_dof";
    private static final String PERF_MOTION_BLUR = "gfx_motion_blur";
    private static final String PERF_MODERN_SHADERS = "gfx_modern_shaders";
    private static final String PERF_SHADOW_SIZE = "gfx_shadow_size";
    private static final String PERF_REFLECTION_RES = "gfx_reflection_res";
    private static final String PERF_DRAW_DIST = "gfx_draw_dist";
    private static final String PERF_TOUCH_CONTROLS = "ctrl_touch";
    private static final String PERF_SONY_FEATURES = "ctrl_sony";
    private static final String PERF_AUTO_PRECOMPILE = "auto_precompile";
    private static final String PERF_FAST_STREAMING = "fast_streaming";
    private static final String PERF_BENCHMARK_LOG = "benchmark_log";

    private void refreshCacheStatus() {
        if (mCacheStatus == null || mDataRoot == null) return;
        final int gen = mCacheStatusGen.incrementAndGet();
        final Context appCtx = getApplicationContext();
        final File dataRoot = mDataRoot;
        final String driverMode = currentDriverMode();
        final boolean installed = !mInstallerReady || mInstalled;
        mBgExecutor.execute(() -> {
            if (mCacheStatusGen.get() != gen) return;
            String fp = PrecompileActivity.computeFingerprint(appCtx, dataRoot, driverMode);
            JSONObject state = PrecompileActivity.readSavedState(appCtx);
            boolean ready = state != null && !fp.isEmpty()
                    && fp.equals(state.optString("fingerprint", ""));
            final String textValue;
            final int colorRes;
            if (!installed) {
                textValue = "";
                colorRes = R.color.picker_muted;
            } else if (ready) {
                int shaders = state.optInt("shadersWarmed", 0);
                int pipelines = state.optInt("pipelinesCompiled", 0);
                textValue = String.format(Locale.ROOT,
                        "Cache ready · %d shaders · %d pipelines", shaders, pipelines);
                colorRes = R.color.picker_text;
            } else {
                textValue = "Precompile needed (first run or files/settings changed)";
                colorRes = R.color.picker_muted;
            }
            mMain.post(() -> {
                if (isFinishing() || isDestroyed() || mCacheStatus == null
                        || mCacheStatusGen.get() != gen) return;
                mCacheStatus.setText(textValue);
                mCacheStatus.setTextColor(color(colorRes));
            });
        });
    }

    private android.content.SharedPreferences perfTestPreferences() {
        return getSharedPreferences(PERF_PREFERENCES, Context.MODE_PRIVATE);
    }

    private static String normalizeResKey(String res) {
        if (res == null || res.isEmpty()) return "auto";
        if ("1280x720".equals(res)) return "720p_full";
        if ("1600x900".equals(res)) return "900p";
        if ("1920x1080".equals(res)) return "1080p";
        return res;
    }

    private static String normalizeUpscalerKey(String up) {
        if (up == null || up.isEmpty() || up.startsWith("fsr3")) return "cas";
        return up;
    }

    private void refreshPerfSummary() {
        if (mPerfSummary == null) return;
        android.content.SharedPreferences perf = perfTestPreferences();
        int fps = perf.getInt(PERF_FPS_TARGET, -1);
        String fpsStr = fps == -1 ? "Auto 60" : (fps == 0 ? "Unlocked" : fps + " FPS");
        String res = normalizeResKey(perf.getString(PERF_SURFACE_RES, "auto"));
        String resStr = "auto".equals(res) ? "Auto"
                : ("720p_full".equals(res) ? "720p Full" : res.toUpperCase(Locale.ROOT));
        if (perf.getBoolean(PERF_STRETCH_FULLSCREEN, true)) resStr += " Stretch";
        String aa = perf.getString(PERF_AA_MODE, "smaa").toUpperCase(Locale.ROOT);
        String up = normalizeUpscalerKey(perf.getString(PERF_UPSCALER, "cas"));
        String upStr = "cas".equals(up) ? "CAS"
                : (up.startsWith("fsr1") ? "FSR1" : "Native");
        String aniso = perf.getString(PERF_ANISO, "16x");
        boolean dofOff = perf.getBoolean(PERF_DISABLE_DOF, true);
        String touch = perf.getString(PERF_TOUCH_CONTROLS, "auto");
        String touchStr = "off".equals(touch) ? "Hidden"
                : ("on".equals(touch) ? "On" : "Auto");
        mPerfSummary.setText(String.format(Locale.ROOT,
                "%s · %s · %s · %s · %s AF%s · Touch %s",
                fpsStr, resStr, aa, upStr, aniso, dofOff ? " · Sharp DoF" : "", touchStr));
        refreshGamepadStatus();
    }

    private void refreshGamepadStatus() {
        if (mGamepadStatus == null) return;
        String padName = findConnectedGamepadName();
        String touchMode = perfTestPreferences().getString(PERF_TOUCH_CONTROLS, "auto");
        if (padName != null) {
            String note = "off".equals(touchMode) ? "touch hidden"
                    : ("on".equals(touchMode) ? "touch forced ON" : "touch auto-hidden");
            mGamepadStatus.setText("Controller: " + padName + " (" + note + ")");
            mGamepadStatus.setTextColor(color(R.color.picker_text));
        } else {
            String note = "off".equals(touchMode) ? "touch hidden" : "touch controls active";
            mGamepadStatus.setText("Controller: none · " + note);
            mGamepadStatus.setTextColor(color(R.color.picker_muted));
        }
    }

    private static String findConnectedGamepadName() {
        try {
            for (int id : InputDevice.getDeviceIds()) {
                InputDevice dev = InputDevice.getDevice(id);
                if (dev == null || dev.isVirtual()) continue;
                int src = dev.getSources();
                boolean isGamepad = (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                        || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
                if (isGamepad) {
                    String name = dev.getName();
                    return (name != null && !name.isEmpty()) ? name : "Gamepad";
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private void showGraphicsInputSettings() {
        android.content.SharedPreferences perf = perfTestPreferences();
        android.app.Dialog dialog = new android.app.Dialog(this);
        dialog.requestWindowFeature(android.view.Window.FEATURE_NO_TITLE);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18), dp(14), dp(18), dp(14));
        card.setBackground(rounded(color(R.color.picker_card), dp(10)));

        TextView title = text("Graphics & Controller settings", 18, R.color.picker_text);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        card.addView(title);

        LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);

        String[] resKeys = {"auto", "540p", "720p", "720p_full", "900p", "1080p"};
        String[] resLabels = {
                "Auto (720p balanced — max 60 FPS)",
                "540p (fastest — low GPU load)",
                "720p (balanced — smooth 60 FPS)",
                "720p Full (crisp — 720p vertical)",
                "900p (sharp — high-end Snapdragon)",
                "1080p (native panel — max sharpness)"};
        RadioGroup resGroup = radioChoice(panel, "Render resolution",
                resLabels, resKeys, normalizeResKey(perf.getString(PERF_SURFACE_RES, "auto")), 7000);

        android.widget.CheckBox stretch = styledCheck("Stretch resolution to fill screen",
                "Fills the entire display edge-to-edge when using lower or custom resolutions.",
                perf.getBoolean(PERF_STRETCH_FULLSCREEN, true));
        panel.addView(stretch, matchWrap(dp(6)));

        String[] aaKeys = {"smaa", "off", "fxaa", "msaa2x", "msaa4x"};
        String[] aaLabels = {
                "SMAA (sharp edges without blur — recommended)",
                "Off (max clarity & FPS)",
                "FXAA (softest edges)",
                "MSAA 2x",
                "MSAA 4x"};
        RadioGroup aaGroup = radioChoice(panel, "Anti-aliasing",
                aaLabels, aaKeys, perf.getString(PERF_AA_MODE, "smaa"), 7100);

        String[] anisoKeys = {"16x", "8x", "4x", "1x"};
        String[] anisoLabels = {
                "16x (crisp roads & signs — recommended)",
                "8x",
                "4x",
                "1x (original)"};
        RadioGroup anisoGroup = radioChoice(panel, "Anisotropic filtering",
                anisoLabels, anisoKeys, perf.getString(PERF_ANISO, "16x"), 7200);

        String[] upKeys = {"cas", "fsr1_uq", "fsr1_q", "fsr1_b", "native"};
        String[] upLabels = {
                "AMD CAS Sharpen (crisp native — recommended)",
                "FSR 1 Ultra Quality (RCAS sharpening)",
                "FSR 1 Quality (RCAS sharpening)",
                "FSR 1 Balanced (higher FPS + sharpening)",
                "Native (direct bilinear scale)"};
        RadioGroup upGroup = radioChoice(panel, "Upscaler & sharpening",
                upLabels, upKeys, normalizeUpscalerKey(perf.getString(PERF_UPSCALER, "cas")), 7300);

        android.widget.CheckBox disableDof = styledCheck("Disable DoF blur (remove cutscene/distance blur)",
                "Stops the game from smearing distant buildings and cutscenes; keeps clarity crisp.",
                perf.getBoolean(PERF_DISABLE_DOF, true));
        panel.addView(disableDof, matchWrap(dp(8)));

        android.widget.CheckBox motionBlur = styledCheck("Motion blur",
                "Title post-process camera blur (off keeps fast driving sharp).",
                perf.getBoolean(PERF_MOTION_BLUR, false));
        panel.addView(motionBlur, matchWrap(dp(4)));

        android.widget.CheckBox modernShaders = styledCheck("Modern shaders (FusionFX bokeh / fog / LUT)",
                "Upgraded lighting, height fog & bloom. Slightly heavier on GPU.",
                perf.getBoolean(PERF_MODERN_SHADERS, false));
        panel.addView(modernShaders, matchWrap(dp(4)));

        int[] shadowValues = {256, 512, 1024};
        String[] shadowLabels = {"Low (256 — fastest)", "Medium (512 — sharper shadows)", "High (1024 — heavy)"};
        RadioGroup shadowGroup = radioChoice(panel, "Shadow map resolution",
                shadowLabels, shadowValues, perf.getInt(PERF_SHADOW_SIZE, 256), 7400);

        String[] reflKeys = {"original", "1080p", "full"};
        String[] reflLabels = {"Original (balanced)", "1080p (sharp water/cars)", "Full"};
        RadioGroup reflGroup = radioChoice(panel, "Reflection resolution",
                reflLabels, reflKeys, perf.getString(PERF_REFLECTION_RES, "original"), 7500);

        String[] distKeys = {"0.75", "1.00", "1.50", "2.00"};
        String[] distLabels = {"0.75x (performance)", "1.00x (console default)", "1.50x (extended)", "2.00x (far)"};
        String distCurrent = String.format(Locale.ROOT, "%.2f", perf.getFloat(PERF_DRAW_DIST, 1.00f));
        RadioGroup distGroup = radioChoice(panel, "World draw distance",
                distLabels, distKeys, distCurrent, 7600);

        TextView ctrlHead = text("Controls & Gamepad", 16, R.color.picker_text);
        ctrlHead.setTypeface(Typeface.DEFAULT_BOLD);
        panel.addView(ctrlHead, matchWrap(dp(12)));

        String detected = findConnectedGamepadName();
        panel.addView(text(detected != null ? "Connected controller: " + detected
                : "No controller connected right now (pair via Bluetooth or USB-C).",
                12, R.color.picker_muted), matchWrap(dp(4)));

        String[] touchKeys = {"auto", "on", "off"};
        String[] touchLabels = {
                "Auto (hide touch overlay when controller connected)",
                "Always ON (show touch controls)",
                "Always OFF (hide touch controls completely)"};
        RadioGroup touchGroup = radioChoice(panel, "On-screen touch controls",
                touchLabels, touchKeys, perf.getString(PERF_TOUCH_CONTROLS, "auto"), 7700);

        android.widget.CheckBox sonyEnabled = styledCheck("Sony / DualSense controller features",
                "Enables DualSense adaptive trigger hints, touchpad & motion/gyro features.",
                perf.getBoolean(PERF_SONY_FEATURES, true));
        panel.addView(sonyEnabled, matchWrap(dp(6)));

        ScrollView scroll = new ScrollView(this);
        scroll.addView(panel);
        card.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.END);
        Button reset = button("Reset", false);
        Button cancel = button("Cancel", false);
        Button save = button("Save", true);
        LinearLayout.LayoutParams resetParams = new LinearLayout.LayoutParams(dp(96), dp(42));
        LinearLayout.LayoutParams cancelParams = new LinearLayout.LayoutParams(dp(110), dp(42));
        cancelParams.leftMargin = dp(10);
        LinearLayout.LayoutParams saveParams = new LinearLayout.LayoutParams(dp(110), dp(42));
        saveParams.leftMargin = dp(10);
        buttons.addView(reset, resetParams);
        buttons.addView(cancel, cancelParams);
        buttons.addView(save, saveParams);
        card.addView(buttons, matchWrap(dp(10)));

        reset.setOnClickListener(v -> {
            resGroup.check(7000);
            stretch.setChecked(true);
            aaGroup.check(7100);
            anisoGroup.check(7200);
            upGroup.check(7300);
            disableDof.setChecked(true);
            motionBlur.setChecked(false);
            modernShaders.setChecked(false);
            shadowGroup.check(7400);
            reflGroup.check(7500);
            distGroup.check(7600 + 1);
            touchGroup.check(7700);
            sonyEnabled.setChecked(true);
        });
        cancel.setOnClickListener(v -> dialog.dismiss());
        save.setOnClickListener(v -> {
            perf.edit()
                    .putString(PERF_SURFACE_RES, checkedKey(resGroup, resKeys, 7000, "auto"))
                    .putBoolean(PERF_STRETCH_FULLSCREEN, stretch.isChecked())
                    .putString(PERF_AA_MODE, checkedKey(aaGroup, aaKeys, 7100, "smaa"))
                    .putString(PERF_ANISO, checkedKey(anisoGroup, anisoKeys, 7200, "16x"))
                    .putString(PERF_UPSCALER, checkedKey(upGroup, upKeys, 7300, "cas"))
                    .putBoolean(PERF_DISABLE_DOF, disableDof.isChecked())
                    .putBoolean(PERF_MOTION_BLUR, motionBlur.isChecked())
                    .putBoolean(PERF_MODERN_SHADERS, modernShaders.isChecked())
                    .putInt(PERF_SHADOW_SIZE, shadowValues[checkedIndex(shadowGroup, shadowValues.length, 7400, 0)])
                    .putString(PERF_REFLECTION_RES, checkedKey(reflGroup, reflKeys, 7500, "original"))
                    .putFloat(PERF_DRAW_DIST, Float.parseFloat(checkedKey(distGroup, distKeys, 7600, "1.00")))
                    .putString(PERF_TOUCH_CONTROLS, checkedKey(touchGroup, touchKeys, 7700, "auto"))
                    .putBoolean(PERF_SONY_FEATURES, sonyEnabled.isChecked())
                    .apply();
            refreshPerfSummary();
            refreshCacheStatus();
            dialog.dismiss();
        });

        dialog.setContentView(card);
        android.view.Window window = dialog.getWindow();
        if (window != null) {
            window.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(Color.TRANSPARENT));
            android.util.DisplayMetrics metrics = getResources().getDisplayMetrics();
            window.setLayout(Math.min(dp(600), (int) (metrics.widthPixels * 0.92f)),
                    (int) (metrics.heightPixels * 0.92f));
            window.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        }
        dialog.show();
        save.requestFocus();
    }

    private void showPerformanceTestSettings() {
        android.content.SharedPreferences perf = perfTestPreferences();
        android.app.Dialog dialog = new android.app.Dialog(this);
        dialog.requestWindowFeature(android.view.Window.FEATURE_NO_TITLE);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18), dp(14), dp(18), dp(14));
        card.setBackground(rounded(color(R.color.picker_card), dp(10)));

        TextView title = text("Performance & FPS settings", 18, R.color.picker_text);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        card.addView(title);

        TextView presetTitle = text("Quick presets (tap then Save):", 13, R.color.picker_muted);
        card.addView(presetTitle, matchWrap(dp(6)));

        LinearLayout presets = new LinearLayout(this);
        presets.setOrientation(LinearLayout.HORIZONTAL);
        Button preset60 = button("60 FPS Crisp", true);
        preset60.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        Button preset40 = button("40 FPS LTPO", false);
        preset40.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        Button preset30 = button("30 FPS Max", false);
        preset30.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        presets.addView(preset60, new LinearLayout.LayoutParams(0, dp(36), 1f));
        LinearLayout.LayoutParams p40 = new LinearLayout.LayoutParams(0, dp(36), 1f);
        p40.leftMargin = dp(8);
        presets.addView(preset40, p40);
        LinearLayout.LayoutParams p30 = new LinearLayout.LayoutParams(0, dp(36), 1f);
        p30.leftMargin = dp(8);
        presets.addView(preset30, p30);
        card.addView(presets, matchWrap(dp(4)));

        LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);

        int[] fpsValues = {-1, 60, 40, 30, 0};
        String[] fpsLabels = {
                "Auto (60 FPS on Adreno 7xx+)",
                "60 FPS (smooth with FusionFix timing)",
                "40 FPS (80/120 Hz LTPO balanced)",
                "30 FPS (cooler / max visuals)",
                "Unlocked (0)"};
        RadioGroup fpsGroup = radioChoice(panel, "FPS target override",
                fpsLabels, fpsValues, perf.getInt(PERF_FPS_TARGET, -1), 3000);

        String[] resKeys = {"auto", "540p", "720p", "720p_full", "900p", "1080p"};
        String[] resLabels = {
                "Auto (720p balanced — max 60 FPS)",
                "540p (fastest — low GPU load)",
                "720p (balanced — smooth 60 FPS)",
                "720p Full (crisp — 720p vertical)",
                "900p (sharp — high-end Snapdragon)",
                "1080p (native panel — max sharpness)"};
        String currentRes = normalizeResKey(perf.getString(PERF_SURFACE_RES, "auto"));
        RadioGroup resGroup = radioChoice(panel, "Render resolution (stretched fullscreen)",
                resLabels, resKeys, currentRes, 5000);

        String[] turnipKeys = {"auto", "sysmem", "gmem"};
        String[] turnipLabels = {
                "Auto (Sysmem — recommended for low latency)",
                "Sysmem (lower pass overhead)",
                "FlexRender / GMEM (experimental tiling)"};
        String currentTurnip = perf.getString(PERF_TURNIP_MODE, "auto");
        int currentTurnipIdx = 0;
        for (int i = 0; i < turnipKeys.length; ++i) {
            if (turnipKeys[i].equals(currentTurnip)) currentTurnipIdx = i;
        }
        RadioGroup turnipGroup = radioChoice(panel, "Turnip rendering mode",
                turnipLabels, new int[] {0, 1, 2}, currentTurnipIdx, 4000);

        float[] densityValues = {0.40f, 0.55f, 0.75f, 1.00f};
        String[] densityLabels = {
                "Low (0.40 — less CPU traffic/ped load)",
                "Balanced (0.55 — default)",
                "High (0.75 — lively city)",
                "Full (1.00 — original console density)"};
        float currentDensity = perf.getFloat(PERF_DENSITY_SCALE, 0.55f);
        int currentDensityIdx = 1;
        for (int i = 0; i < densityValues.length; ++i) {
            if (Math.abs(densityValues[i] - currentDensity) < 0.05f) currentDensityIdx = i;
        }
        RadioGroup densityGroup = radioChoice(panel, "Traffic & pedestrian density",
                densityLabels, new int[] {0, 1, 2, 3}, currentDensityIdx, 6000);

        android.widget.CheckBox pinThreads = styledCheck("Big-core thread pinning",
                "Keep hot game and renderer threads on performance/prime cores (recommended).",
                perf.getBoolean(PERF_PIN_HOT_THREADS, true));
        panel.addView(pinThreads, matchWrap(dp(10)));
        android.widget.CheckBox autoPrecompile = styledCheck("Auto-precompile shaders on launch",
                "Precompiles shaders, pipelines & RPF cache on first launch or whenever game files, driver or shader settings change.",
                perf.getBoolean(PERF_AUTO_PRECOMPILE, true));
        panel.addView(autoPrecompile, matchWrap(dp(4)));
        android.widget.CheckBox fastStreaming = styledCheck("Fast map streaming & RAM cache",
                "Uses a host RAM block cache for .img/.rpf archives, prewarms map TOCs & requests chunks earlier.",
                perf.getBoolean(PERF_FAST_STREAMING, true));
        panel.addView(fastStreaming, matchWrap(dp(4)));
        android.widget.CheckBox benchmarkLog = styledCheck("Silent session benchmark report",
                "Writes frame-time percentiles, GPU temp, audio & cache stats to last_benchmark.txt on pause/exit.",
                perf.getBoolean(PERF_BENCHMARK_LOG, true));
        panel.addView(benchmarkLog, matchWrap(dp(4)));
        android.widget.CheckBox highFpsFixes = styledCheck("High-FPS gameplay fixes",
                "Fixes 60 FPS physics min-step, ladders, boat/water forces, handbrake camera, blips & spinner.",
                perf.getBoolean(PERF_HIGH_FPS_FIXES, true));
        panel.addView(highFpsFixes, matchWrap(dp(4)));
        android.widget.CheckBox fpsGuard = styledCheck("Auto FPS guard (reflections)",
                "Drops environment reflection rate to every 2nd frame if frame pacing misses target.",
                perf.getBoolean(PERF_FPS_GUARD, false));
        panel.addView(fpsGuard, matchWrap(dp(4)));
        android.widget.CheckBox turbo = styledCheck("GPU turbo",
                "Keeps the Adreno GPU at its highest clock. More heat and battery use.",
                perf.getBoolean(PERF_GPU_TURBO, false));
        panel.addView(turbo, matchWrap(dp(4)));
        android.widget.CheckBox sustained = styledCheck("Sustained performance mode",
                "Asks Android for steady clocks the device can hold without throttling "
                        + "(where supported). Cooler, but the peak speed may be lower.",
                perf.getBoolean(PERF_SUSTAINED, false));
        panel.addView(sustained, matchWrap(dp(4)));
        android.widget.CheckBox thermalGuard = styledCheck("Thermal guard",
                "Lowers the draw distance before the device starts throttling and restores it "
                        + "after it has cooled down.",
                perf.getBoolean(PERF_THERMAL_GUARD, false));
        panel.addView(thermalGuard, matchWrap(dp(4)));
        android.widget.CheckBox safeMode = styledCheck("Safe mode (for bug reports)",
                "Turns off the port's speed shortcuts and gameplay tweaks. Slower. If a bug is "
                        + "gone in safe mode, mention it in your issue.",
                perf.getBoolean(PERF_SAFE_MODE, false));
        panel.addView(safeMode, matchWrap(dp(4)));

        TextView lowEndHeader = text("Low-end test tweaks (may degrade visuals):", 13, R.color.picker_error);
        lowEndHeader.setTypeface(Typeface.DEFAULT_BOLD);
        panel.addView(lowEndHeader, matchWrap(dp(12)));

        android.widget.CheckBox drawDistance = styledCheck("Draw distance 0.5",
                "Fixed half draw distance; the dynamic draw distance is turned off.",
                perf.getBoolean(PERF_HALF_DRAW_DISTANCE, false));
        panel.addView(drawDistance, matchWrap(dp(4)));
        android.widget.CheckBox shadows = styledCheck("Sun shadows off",
                "Nothing casts a sun shadow; the shadow map is not drawn.",
                perf.getBoolean(PERF_SHADOWS_OFF, false));
        panel.addView(shadows, matchWrap(dp(4)));

        RadioGroup water = intervalChoice(panel, "Water reflections",
                perf.getInt(PERF_WATER_REFLECTIONS, 1), 1000);
        RadioGroup other = intervalChoice(panel, "Other reflections (cars, windows)",
                perf.getInt(PERF_OTHER_REFLECTIONS, 1), 2000);
        panel.addView(text("Off: the surface shows a plain colour instead of a reflection.",
                12, R.color.picker_muted), matchWrap(dp(4)));

        preset60.setOnClickListener(v -> {
            fpsGroup.check(3000 + 1); // 60 FPS
            resGroup.check(5000 + 0); // Auto
            turnipGroup.check(4000 + 0); // Auto
            densityGroup.check(6000 + 1); // 0.55
            pinThreads.setChecked(true);
            highFpsFixes.setChecked(true);
            fpsGuard.setChecked(false);
            drawDistance.setChecked(false);
            shadows.setChecked(false);
            water.check(1011);
            other.check(2011);
        });
        preset40.setOnClickListener(v -> {
            fpsGroup.check(3000 + 2); // 40 FPS
            resGroup.check(5000 + 0);
            turnipGroup.check(4000 + 0);
            densityGroup.check(6000 + 2); // 0.75
            pinThreads.setChecked(true);
            highFpsFixes.setChecked(true);
            fpsGuard.setChecked(false);
            drawDistance.setChecked(false);
            shadows.setChecked(false);
            water.check(1011);
            other.check(2011);
        });
        preset30.setOnClickListener(v -> {
            fpsGroup.check(3000 + 3); // 30 FPS
            resGroup.check(5000 + 0);
            turnipGroup.check(4000 + 0);
            densityGroup.check(6000 + 3); // 1.00
            pinThreads.setChecked(true);
            highFpsFixes.setChecked(true);
            fpsGuard.setChecked(false);
            drawDistance.setChecked(false);
            shadows.setChecked(false);
            water.check(1011);
            other.check(2011);
        });

        ScrollView scroll = new ScrollView(this);
        scroll.addView(panel);
        card.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.END);
        Button reset = button("Reset", false);
        Button cancel = button("Cancel", false);
        Button save = button("Save", true);
        LinearLayout.LayoutParams resetParams = new LinearLayout.LayoutParams(dp(96), dp(42));
        LinearLayout.LayoutParams cancelParams = new LinearLayout.LayoutParams(dp(110), dp(42));
        cancelParams.leftMargin = dp(10);
        LinearLayout.LayoutParams saveParams = new LinearLayout.LayoutParams(dp(110), dp(42));
        saveParams.leftMargin = dp(10);
        buttons.addView(reset, resetParams);
        buttons.addView(cancel, cancelParams);
        buttons.addView(save, saveParams);
        card.addView(buttons, matchWrap(dp(10)));

        reset.setOnClickListener(v -> {
            fpsGroup.check(3000 + 0);
            resGroup.check(5000 + 0);
            turnipGroup.check(4000 + 0);
            densityGroup.check(6000 + 1);
            pinThreads.setChecked(true);
            autoPrecompile.setChecked(true);
            fastStreaming.setChecked(true);
            benchmarkLog.setChecked(true);
            highFpsFixes.setChecked(true);
            fpsGuard.setChecked(false);
            turbo.setChecked(false);
            sustained.setChecked(false);
            thermalGuard.setChecked(false);
            safeMode.setChecked(false);
            drawDistance.setChecked(false);
            shadows.setChecked(false);
            water.check(1011);
            other.check(2011);
        });
        cancel.setOnClickListener(v -> dialog.dismiss());
        save.setOnClickListener(v -> {
            int chosenFps = -1;
            int fpsIdx = fpsGroup.getCheckedRadioButtonId() - 3000;
            if (fpsIdx >= 0 && fpsIdx < fpsValues.length) chosenFps = fpsValues[fpsIdx];
            int resIdx = resGroup.getCheckedRadioButtonId() - 5000;
            String chosenRes = (resIdx >= 0 && resIdx < resKeys.length) ? resKeys[resIdx] : "auto";
            int turnipIdx = turnipGroup.getCheckedRadioButtonId() - 4000;
            String chosenTurnip = (turnipIdx >= 0 && turnipIdx < turnipKeys.length)
                    ? turnipKeys[turnipIdx] : "auto";
            int densityIdx = densityGroup.getCheckedRadioButtonId() - 6000;
            float chosenDensity = (densityIdx >= 0 && densityIdx < densityValues.length)
                    ? densityValues[densityIdx] : 0.55f;
            perf.edit()
                    .putInt(PERF_FPS_TARGET, chosenFps)
                    .putString(PERF_SURFACE_RES, chosenRes)
                    .putString(PERF_TURNIP_MODE, chosenTurnip)
                    .putFloat(PERF_DENSITY_SCALE, chosenDensity)
                    .putBoolean(PERF_PIN_HOT_THREADS, pinThreads.isChecked())
                    .putBoolean(PERF_AUTO_PRECOMPILE, autoPrecompile.isChecked())
                    .putBoolean(PERF_FAST_STREAMING, fastStreaming.isChecked())
                    .putBoolean(PERF_BENCHMARK_LOG, benchmarkLog.isChecked())
                    .putBoolean(PERF_HIGH_FPS_FIXES, highFpsFixes.isChecked())
                    .putBoolean(PERF_FPS_GUARD, fpsGuard.isChecked())
                    .putBoolean(PERF_HALF_DRAW_DISTANCE, drawDistance.isChecked())
                    .putBoolean(PERF_SHADOWS_OFF, shadows.isChecked())
                    .putBoolean(PERF_GPU_TURBO, turbo.isChecked())
                    .putBoolean(PERF_SUSTAINED, sustained.isChecked())
                    .putBoolean(PERF_THERMAL_GUARD, thermalGuard.isChecked())
                    .putBoolean(PERF_SAFE_MODE, safeMode.isChecked())
                    .putInt(PERF_WATER_REFLECTIONS, checkedInterval(water, 1000))
                    .putInt(PERF_OTHER_REFLECTIONS, checkedInterval(other, 2000))
                    .apply();
            refreshPerfSummary();
            refreshCacheStatus();
            dialog.dismiss();
        });

        dialog.setContentView(card);
        android.view.Window window = dialog.getWindow();
        if (window != null) {
            window.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(Color.TRANSPARENT));
            android.util.DisplayMetrics metrics = getResources().getDisplayMetrics();
            window.setLayout(Math.min(dp(580), (int) (metrics.widthPixels * 0.9f)),
                    (int) (metrics.heightPixels * 0.92f));
            window.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        }
        dialog.show();
        save.requestFocus();
    }

    private RadioGroup radioChoice(LinearLayout panel, String title, String[] labels, String[] keys,
                                   String currentKey, int idBase) {
        int[] indices = new int[labels.length];
        int selected = 0;
        for (int i = 0; i < labels.length; ++i) {
            indices[i] = i;
            if (keys[i].equals(currentKey)) selected = i;
        }
        return radioChoice(panel, title, labels, indices, selected, idBase);
    }

    private static int checkedIndex(RadioGroup group, int count, int idBase, int fallback) {
        int idx = group.getCheckedRadioButtonId() - idBase;
        return (idx >= 0 && idx < count) ? idx : fallback;
    }

    private static String checkedKey(RadioGroup group, String[] keys, int idBase, String fallback) {
        int idx = group.getCheckedRadioButtonId() - idBase;
        return (idx >= 0 && idx < keys.length) ? keys[idx] : fallback;
    }

    private RadioGroup radioChoice(LinearLayout panel, String title, String[] labels, int[] values,
                                   int currentValue, int idBase) {
        TextView heading = text(title, 15, R.color.picker_text);
        heading.setTypeface(Typeface.DEFAULT_BOLD);
        panel.addView(heading, matchWrap(dp(10)));
        RadioGroup group = new RadioGroup(this);
        int selectedIndex = 0;
        for (int i = 0; i < labels.length; ++i) {
            RadioButton choice = new RadioButton(this);
            choice.setId(idBase + i);
            choice.setText(labels[i]);
            choice.setTextColor(color(R.color.picker_text));
            choice.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
            choice.setPadding(dp(6), dp(5), dp(6), dp(5));
            choice.setBackground(focusBackground(Color.TRANSPARENT));
            choice.setFocusable(true);
            group.addView(choice);
            if (values[i] == currentValue) selectedIndex = i;
        }
        group.check(idBase + selectedIndex);
        panel.addView(group, matchWrap(dp(2)));
        return group;
    }

    /** A check box in the launcher's style: label, muted note, gamepad focus outline. */
    private android.widget.CheckBox styledCheck(String label, String note, boolean checked) {
        android.widget.CheckBox box = new android.widget.CheckBox(this);
        android.text.SpannableStringBuilder text = new android.text.SpannableStringBuilder(label);
        text.append('\n');
        int start = text.length();
        text.append(note);
        text.setSpan(new android.text.style.RelativeSizeSpan(0.8f), start, text.length(), 0);
        text.setSpan(new android.text.style.ForegroundColorSpan(color(R.color.picker_muted)),
                start, text.length(), 0);
        box.setText(text);
        box.setTextColor(color(R.color.picker_text));
        box.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        box.setPadding(dp(6), dp(8), dp(6), dp(8));
        box.setBackground(focusBackground(Color.TRANSPARENT));
        box.setFocusable(true);
        box.setChecked(checked);
        return box;
    }

    // Every frame / every 2nd / every 3rd frame / off; radio ids are base + 10 + interval.
    private RadioGroup intervalChoice(LinearLayout panel, String title, int current, int idBase) {
        TextView heading = text(title, 15, R.color.picker_text);
        heading.setTypeface(Typeface.DEFAULT_BOLD);
        panel.addView(heading, matchWrap(dp(14)));
        RadioGroup group = new RadioGroup(this);
        String[] labels = {"Every frame", "Every 2nd frame", "Every 3rd frame", "Off"};
        int[] intervals = {1, 2, 3, 0};
        for (int i = 0; i < labels.length; ++i) {
            RadioButton choice = new RadioButton(this);
            choice.setId(idBase + 10 + intervals[i]);
            choice.setText(labels[i]);
            choice.setTextColor(color(R.color.picker_text));
            choice.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
            choice.setPadding(dp(6), dp(6), dp(6), dp(6));
            choice.setBackground(focusBackground(Color.TRANSPARENT));
            choice.setFocusable(true);
            group.addView(choice);
        }
        boolean known = false;
        for (int interval : intervals) known |= interval == current;
        group.check(idBase + 10 + (known ? current : 1));
        panel.addView(group, matchWrap(dp(4)));
        return group;
    }

    private static int checkedInterval(RadioGroup group, int idBase) {
        int interval = group.getCheckedRadioButtonId() - idBase - 10;
        return interval >= 0 && interval <= 3 ? interval : 1;
    }

    private void play(boolean debugLog) {
        if (mBusy) return;
        if (Installer.running()) {
            toast("The game is being installed.");
            return;
        }
        if (mInstallerReady && !mInstalled) {
            toast("Install the game first (Game panel on the right).");
            return;
        }
        setBusy(true);
        new Thread(() -> {
            // A game process from an earlier session keeps the driver it
            // started with; end it so this launch uses the current choice.
            stopGameProcess();
            DebugLog.stopLeftovers(mDataRoot);
            boolean autoPre = perfTestPreferences().getBoolean(PERF_AUTO_PRECOMPILE, true);
            boolean skipPre = getIntent() != null && getIntent().getBooleanExtra("skip_precompile", false);
            String neededFp = null;
            if (autoPre && !skipPre) {
                String fp = PrecompileActivity.computeFingerprint(this, mDataRoot, currentDriverMode());
                JSONObject saved = PrecompileActivity.readSavedState(this);
                if (saved == null || !fp.equals(saved.optString("fingerprint", ""))) {
                    neededFp = fp;
                }
            }
            final String fpToRun = neededFp;
            mMain.post(() -> {
                setBusy(false);
                if (fpToRun != null) {
                    launchPrecompile(true, debugLog, fpToRun);
                    return;
                }
                startHashCityActivity(debugLog);
            });
        }, "LaunchGame").start();
    }

    @SuppressWarnings("deprecation")
    private void launchPrecompile(boolean launchGameAfter, boolean debugLog, String precomputedFp) {
        mLaunchAfterPrecompile = launchGameAfter;
        mLaunchDebugAfterPrecompile = debugLog;
        Intent intent = new Intent(this, PrecompileActivity.class);
        intent.putExtra(HashCityActivity.EXTRA_TURNIP_MODE,
                perfTestPreferences().getString(PERF_TURNIP_MODE, "auto"));
        if (precomputedFp != null && !precomputedFp.isEmpty()) {
            intent.putExtra(PrecompileActivity.EXTRA_FINGERPRINT, precomputedFp);
        }
        startActivityForResult(intent, REQUEST_PRECOMPILE);
    }

    private void showToolsDialog() {
        android.app.Dialog dialog = new android.app.Dialog(this);
        dialog.requestWindowFeature(android.view.Window.FEATURE_NO_TITLE);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18), dp(14), dp(18), dp(14));
        card.setBackground(rounded(color(R.color.picker_card), dp(10)));

        TextView title = text("Tools & Utilities", 18, R.color.picker_text);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        card.addView(title);
        card.addView(text("Archive verification, saves backup, caches & session benchmark.",
                12, R.color.picker_muted), matchWrap(dp(4)));

        LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);

        Button verifyBtn = button("Verify Game Files (RPF Validator)", false);
        verifyBtn.setOnClickListener(v -> {
            dialog.dismiss();
            verifyGameFiles();
        });
        panel.addView(verifyBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(36)));

        Button backupBtn = button("Backup Saves (.zip)", false);
        backupBtn.setOnClickListener(v -> {
            dialog.dismiss();
            startBackupSaves();
        });
        LinearLayout.LayoutParams toolP = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(36));
        toolP.topMargin = dp(6);
        panel.addView(backupBtn, toolP);

        Button restoreBtn = button("Restore Saves (.zip)", false);
        restoreBtn.setOnClickListener(v -> {
            dialog.dismiss();
            startRestoreSaves();
        });
        LinearLayout.LayoutParams toolP2 = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(36));
        toolP2.topMargin = dp(6);
        panel.addView(restoreBtn, toolP2);

        Button clearBtn = button("Clear Shader & Pipeline Cache", false);
        clearBtn.setOnClickListener(v -> {
            dialog.dismiss();
            confirmClearCaches();
        });
        LinearLayout.LayoutParams toolP3 = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(36));
        toolP3.topMargin = dp(6);
        panel.addView(clearBtn, toolP3);

        Button benchBtn = button("Last Benchmark Report", true);
        benchBtn.setOnClickListener(v -> {
            dialog.dismiss();
            showLastBenchmarkReport();
        });
        LinearLayout.LayoutParams toolP4 = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(36));
        toolP4.topMargin = dp(6);
        panel.addView(benchBtn, toolP4);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(panel);
        LinearLayout.LayoutParams scrollP = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        scrollP.topMargin = dp(8);
        card.addView(scroll, scrollP);

        LinearLayout footer = new LinearLayout(this);
        footer.setOrientation(LinearLayout.HORIZONTAL);
        footer.setGravity(Gravity.END);
        Button close = button("Close", false);
        close.setOnClickListener(v -> dialog.dismiss());
        footer.addView(close, new LinearLayout.LayoutParams(dp(110), dp(36)));
        card.addView(footer, matchWrap(dp(8)));

        dialog.setContentView(card);
        android.view.Window window = dialog.getWindow();
        if (window != null) {
            window.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(Color.TRANSPARENT));
            android.util.DisplayMetrics metrics = getResources().getDisplayMetrics();
            window.setLayout(Math.min(dp(500), (int) (metrics.widthPixels * 0.88f)),
                    Math.min(dp(480), (int) (metrics.heightPixels * 0.92f)));
            window.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        }
        dialog.show();
        verifyBtn.requestFocus();
    }

    private void showTextResultDialog(String titleText, String bodyText, boolean monospace, boolean allowCopy) {
        AlertDialog.Builder builder = new AlertDialog.Builder(this);
        builder.setTitle(titleText);
        ScrollView scroll = new ScrollView(this);
        TextView view = new TextView(this);
        view.setPadding(dp(18), dp(12), dp(18), dp(12));
        view.setText(bodyText);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, monospace ? 12 : 13);
        if (monospace) view.setTypeface(Typeface.MONOSPACE);
        view.setTextIsSelectable(true);
        scroll.addView(view);
        builder.setView(scroll);
        if (allowCopy) {
            builder.setNeutralButton("Copy", (d, w) -> {
                ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) {
                    cm.setPrimaryClip(ClipData.newPlainText("HashCity", bodyText));
                    toast("Copied to clipboard");
                }
            });
        }
        builder.setPositiveButton("OK", null);
        if (!isFinishing() && !isDestroyed()) {
            trackDialog(builder.show());
        }
    }

    private void verifyGameFiles() {
        if (mBusy) return;
        File dataRoot = mDataRoot != null ? mDataRoot : HashCityActivity.resolveDataRoot(this);
        File appDir = HashCityActivity.resolveAppDir(dataRoot);
        File gameRoot = new File(appDir, "game");
        if (!gameRoot.isDirectory()) {
            toast("Game folder not found: " + gameRoot.getAbsolutePath());
            return;
        }
        setBusy(true);
        final Context appCtx = getApplicationContext();
        mBgExecutor.execute(() -> {
            String summary;
            boolean ok = false;
            try {
                if (!Installer.load(appCtx)) {
                    summary = "Failed to load native validator.";
                } else {
                    File dlcRoot = new File(appDir, "dlc");
                    File outIndex = new File(HashCityActivity.resolveInternalShaderCacheDir(appCtx),
                            "rpf_index.json");
                    String json = Installer.nativeInspectRpfArchives(
                            gameRoot.getAbsolutePath(), dlcRoot.getAbsolutePath(),
                            outIndex.getAbsolutePath());
                    JSONObject obj = new JSONObject(json);
                    ok = obj.optBoolean("ok", false);
                    int total = obj.optInt("total", 0);
                    int valid = obj.optInt("valid", 0);
                    int corrupt = obj.optInt("corrupt", 0);
                    boolean hasXex = obj.optBoolean("hasXex", false);
                    double gb = obj.optLong("totalBytes", 0L) / (1024.0 * 1024.0 * 1024.0);
                    StringBuilder sb = new StringBuilder();
                    sb.append(String.format(Locale.ROOT,
                            "Archives: %d / %d valid  |  %d corrupt  |  %.2f GB\n\n",
                            valid, total, corrupt, gb));
                    JSONObject cats = obj.optJSONObject("categories");
                    if (cats != null) {
                        sb.append("Categories:\n");
                        Iterator<String> keys = cats.keys();
                        while (keys.hasNext()) {
                            String k = keys.next();
                            sb.append("  • ").append(k).append(": ").append(cats.optInt(k, 0)).append('\n');
                        }
                    }
                    org.json.JSONArray bad = obj.optJSONArray("corruptFiles");
                    if (bad != null && bad.length() > 0) {
                        sb.append("\nCorrupt / unreadable archives:\n");
                        for (int i = 0; i < bad.length(); ++i) {
                            sb.append("  ✗ ").append(bad.optString(i)).append('\n');
                        }
                    } else if (!hasXex) {
                        sb.append("\nMissing default.xex in game/ or game/update/.");
                    } else if (!ok && obj.has("error")) {
                        sb.append("\nError: ").append(obj.optString("error"));
                    } else {
                        sb.append("\nAll RPF headers verified cleanly.");
                    }
                    summary = sb.toString();
                }
            } catch (Throwable t) {
                summary = "Verification failed: " + t.getMessage();
            }
            final String finalSummary = summary;
            final boolean finalOk = ok;
            mMain.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                setBusy(false);
                showTextResultDialog(
                        finalOk ? "Game Files Verified" : "Game Verification Issue",
                        finalSummary, false, true);
            });
        });
    }

    @SuppressWarnings("deprecation")
    private void startBackupSaves() {
        File dataRoot = mDataRoot != null ? mDataRoot : HashCityActivity.resolveDataRoot(this);
        File savesDir = new File(HashCityActivity.resolveAppDir(dataRoot), "saves");
        File[] children = savesDir.listFiles();
        if (!savesDir.isDirectory() || children == null || children.length == 0) {
            toast("No save files found in " + savesDir.getAbsolutePath());
            return;
        }
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmm", Locale.ROOT).format(new Date());
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("application/zip");
        intent.putExtra(Intent.EXTRA_TITLE, "HashCity-saves-" + stamp + ".zip");
        try {
            startActivityForResult(intent, REQUEST_BACKUP_SAVES);
        } catch (Exception e) {
            toast("No file picker is available on this device.");
        }
    }

    private void runBackupSaves(Uri uri) {
        File dataRoot = mDataRoot != null ? mDataRoot : HashCityActivity.resolveDataRoot(this);
        File savesDir = new File(HashCityActivity.resolveAppDir(dataRoot), "saves");
        setBusy(true);
        final Context appCtx = getApplicationContext();
        mBgExecutor.execute(() -> {
            String message;
            try (OutputStream raw = appCtx.getContentResolver().openOutputStream(uri)) {
                if (raw == null) throw new IOException("Cannot open destination file");
                int[] count = {0};
                long[] bytes = {0L};
                try (ZipOutputStream zos = new ZipOutputStream(raw)) {
                    zipDirectory(savesDir, "", zos, count, bytes);
                }
                message = String.format(Locale.ROOT, "Backed up %d save files (%.1f KB).",
                        count[0], bytes[0] / 1024.0);
            } catch (IOException | RuntimeException e) {
                message = "Backup failed: " + e.getMessage();
            }
            final String msg = message;
            mMain.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                setBusy(false);
                toast(msg);
            });
        });
    }

    private static void zipDirectory(File dir, String prefix, ZipOutputStream zos,
                                     int[] count, long[] bytes) throws IOException {
        File[] entries = dir.listFiles();
        if (entries == null) return;
        byte[] buf = new byte[65536];
        for (File f : entries) {
            String rel = prefix.isEmpty() ? f.getName() : (prefix + "/" + f.getName());
            if (f.isDirectory()) {
                zipDirectory(f, rel, zos, count, bytes);
            } else if (f.isFile()) {
                zos.putNextEntry(new ZipEntry(rel));
                try (InputStream in = new FileInputStream(f)) {
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        zos.write(buf, 0, n);
                        bytes[0] += n;
                    }
                }
                zos.closeEntry();
                count[0]++;
            }
        }
    }

    @SuppressWarnings("deprecation")
    private void startRestoreSaves() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.putExtra(Intent.EXTRA_MIME_TYPES, new String[] {
                "application/zip", "application/x-zip-compressed", "application/octet-stream"});
        try {
            startActivityForResult(intent, REQUEST_RESTORE_SAVES);
        } catch (Exception e) {
            toast("No file picker is available on this device.");
        }
    }

    private void runRestoreSaves(Uri uri) {
        File dataRoot = mDataRoot != null ? mDataRoot : HashCityActivity.resolveDataRoot(this);
        File appDir = HashCityActivity.resolveAppDir(dataRoot);
        File savesDir = new File(appDir, "saves");
        setBusy(true);
        final Context appCtx = getApplicationContext();
        mBgExecutor.execute(() -> {
            String message;
            long ts = System.currentTimeMillis();
            File staging = new File(appDir, ".saves.restore." + ts);
            File backup = new File(appDir, "saves.bak." + ts);
            try {
                //noinspection ResultOfMethodCallIgnored
                appDir.mkdirs();
                deleteRecursively(staging);
                if (!staging.mkdirs()) throw new IOException("Cannot create staging directory");
                String stagingCanonical = staging.getCanonicalPath() + File.separator;
                int count = 0;
                long total = 0L;
                byte[] buf = new byte[65536];
                try (InputStream raw = appCtx.getContentResolver().openInputStream(uri)) {
                    if (raw == null) throw new IOException("Cannot open selected archive");
                    try (ZipInputStream zis = new ZipInputStream(raw)) {
                        ZipEntry entry;
                        while ((entry = zis.getNextEntry()) != null) {
                            String name = entry.getName();
                            if (name == null || name.isEmpty()) continue;
                            File target = new File(staging, name);
                            String canonical = target.getCanonicalPath();
                            if (!canonical.equals(staging.getCanonicalPath())
                                    && !canonical.startsWith(stagingCanonical)) {
                                throw new IOException("Unsafe path in zip: " + name);
                            }
                            if (entry.isDirectory()) {
                                //noinspection ResultOfMethodCallIgnored
                                target.mkdirs();
                                continue;
                            }
                            File parent = target.getParentFile();
                            if (parent != null) {
                                //noinspection ResultOfMethodCallIgnored
                                parent.mkdirs();
                            }
                            try (OutputStream out = new FileOutputStream(target)) {
                                int n;
                                while ((n = zis.read(buf)) > 0) {
                                    total += n;
                                    if (total > MAX_SAVES_ZIP_BYTES) {
                                        throw new IOException("Archive exceeds 256 MB cap");
                                    }
                                    out.write(buf, 0, n);
                                }
                            }
                            count++;
                        }
                    }
                }
                if (count == 0) throw new IOException("Zip contains no save files");
                boolean hadSaves = savesDir.exists();
                if (hadSaves && !savesDir.renameTo(backup)) {
                    throw new IOException("Failed to stage existing saves backup");
                }
                if (!staging.renameTo(savesDir)) {
                    if (hadSaves) {
                        //noinspection ResultOfMethodCallIgnored
                        backup.renameTo(savesDir);
                    }
                    throw new IOException("Failed to move restored saves into place");
                }
                if (backup.exists()) deleteRecursively(backup);
                message = String.format(Locale.ROOT, "Restored %d save files (%.1f KB).",
                        count, total / 1024.0);
            } catch (IOException | RuntimeException e) {
                deleteRecursively(staging);
                message = "Restore failed: " + e.getMessage();
            }
            final String msg = message;
            mMain.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                setBusy(false);
                toast(msg);
            });
        });
    }

    private void confirmClearCaches() {
        trackDialog(new AlertDialog.Builder(this)
                .setTitle("Clear Shader & Pipeline Cache?")
                .setMessage("Deletes compiled shaders, Vulkan pipelines & Mesa disk cache. "
                        + "Auto-precompile will rebuild them cleanly on the next launch.")
                .setNegativeButton("Cancel", null)
                .setPositiveButton("Clear", (d, w) -> {
                    setBusy(true);
                    final Context appCtx = getApplicationContext();
                    mBgExecutor.execute(() -> {
                        File cacheDir = HashCityActivity.resolveInternalShaderCacheDir(appCtx);
                        File gtaCache = new File(cacheDir, "gta4-native");
                        File mesaCache = new File(appCtx.getCacheDir(), "mesa_shader_cache");
                        File stateJson = new File(cacheDir, PrecompileActivity.PRECOMPILE_STATE_FILE);
                        long freed = folderSizeBytes(gtaCache) + folderSizeBytes(mesaCache)
                                + (stateJson.isFile() ? stateJson.length() : 0L);
                        deleteRecursively(gtaCache);
                        deleteRecursively(mesaCache);
                        //noinspection ResultOfMethodCallIgnored
                        stateJson.delete();
                        mMain.post(() -> {
                            if (isFinishing() || isDestroyed()) return;
                            setBusy(false);
                            refreshCacheStatus();
                            toast(String.format(Locale.ROOT, "Cleared %.1f MB of shader caches",
                                    freed / (1024.0 * 1024.0)));
                        });
                    });
                })
                .show());
    }

    private static long folderSizeBytes(File f) {
        if (f == null || !f.exists()) return 0L;
        if (f.isFile()) return f.length();
        long sum = 0L;
        File[] list = f.listFiles();
        if (list != null) for (File child : list) sum += folderSizeBytes(child);
        return sum;
    }

    private void showLastBenchmarkReport() {
        File dataRoot = mDataRoot != null ? mDataRoot : HashCityActivity.resolveDataRoot(this);
        File reportFile = new File(HashCityActivity.resolveAppDir(dataRoot), "last_benchmark.txt");
        if (!reportFile.isFile()) {
            showTextResultDialog("Last Benchmark Report",
                    "No session benchmark recorded yet.\n\nPlay a session (at least a few seconds) and return Home or exit cleanly to generate "
                            + reportFile.getAbsolutePath(),
                    false, false);
            return;
        }
        try (InputStream in = new FileInputStream(reportFile)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            showTextResultDialog("Last Benchmark Report",
                    out.toString("UTF-8"), true, true);
        } catch (IOException e) {
            toast("Failed to read benchmark report: " + e.getMessage());
        }
    }

    private void startHashCityActivity(boolean debugLog) {
        Intent intent = new Intent(this, HashCityActivity.class);
        if (debugLog) intent.putExtra(HashCityActivity.EXTRA_DEBUG_LOG, true);
        android.content.SharedPreferences perf = perfTestPreferences();
        intent.putExtra(HashCityActivity.EXTRA_FPS_TARGET, perf.getInt(PERF_FPS_TARGET, -1));
        intent.putExtra(HashCityActivity.EXTRA_SURFACE_RES,
                normalizeResKey(perf.getString(PERF_SURFACE_RES, "auto")));
        intent.putExtra(HashCityActivity.EXTRA_TURNIP_MODE,
                perf.getString(PERF_TURNIP_MODE, "auto"));
        intent.putExtra(HashCityActivity.EXTRA_DENSITY_SCALE,
                perf.getFloat(PERF_DENSITY_SCALE, 0.55f));
        intent.putExtra(HashCityActivity.EXTRA_PIN_HOT_THREADS,
                perf.getBoolean(PERF_PIN_HOT_THREADS, true));
        intent.putExtra(HashCityActivity.EXTRA_FAST_STREAMING,
                perf.getBoolean(PERF_FAST_STREAMING, true));
        intent.putExtra(HashCityActivity.EXTRA_BENCHMARK_LOG,
                perf.getBoolean(PERF_BENCHMARK_LOG, true));
        intent.putExtra(HashCityActivity.EXTRA_HIGH_FPS_FIXES,
                perf.getBoolean(PERF_HIGH_FPS_FIXES, true));
        intent.putExtra(HashCityActivity.EXTRA_FPS_GUARD,
                perf.getBoolean(PERF_FPS_GUARD, false));
        intent.putExtra(HashCityActivity.EXTRA_SHADOWS_OFF, perf.getBoolean(PERF_SHADOWS_OFF, false));
        intent.putExtra(HashCityActivity.EXTRA_HALF_DRAW_DISTANCE,
                perf.getBoolean(PERF_HALF_DRAW_DISTANCE, false));
        intent.putExtra(HashCityActivity.EXTRA_GPU_TURBO, perf.getBoolean(PERF_GPU_TURBO, false));
        intent.putExtra(HashCityActivity.EXTRA_SUSTAINED, perf.getBoolean(PERF_SUSTAINED, false));
        intent.putExtra(HashCityActivity.EXTRA_THERMAL_GUARD,
                perf.getBoolean(PERF_THERMAL_GUARD, false));
        intent.putExtra(HashCityActivity.EXTRA_SAFE_MODE, perf.getBoolean(PERF_SAFE_MODE, false));
        intent.putExtra(HashCityActivity.EXTRA_WATER_REFLECTION_INTERVAL,
                perf.getInt(PERF_WATER_REFLECTIONS, 1));
        intent.putExtra(HashCityActivity.EXTRA_OTHER_REFLECTION_INTERVAL,
                perf.getInt(PERF_OTHER_REFLECTIONS, 1));
        intent.putExtra(HashCityActivity.EXTRA_STRETCH_FULLSCREEN,
                perf.getBoolean(PERF_STRETCH_FULLSCREEN, true));
        intent.putExtra(HashCityActivity.EXTRA_AA_MODE,
                perf.getString(PERF_AA_MODE, "smaa"));
        intent.putExtra(HashCityActivity.EXTRA_ANISO,
                perf.getString(PERF_ANISO, "16x"));
        intent.putExtra(HashCityActivity.EXTRA_UPSCALER,
                normalizeUpscalerKey(perf.getString(PERF_UPSCALER, "cas")));
        intent.putExtra(HashCityActivity.EXTRA_DISABLE_DOF,
                perf.getBoolean(PERF_DISABLE_DOF, true));
        intent.putExtra(HashCityActivity.EXTRA_MOTION_BLUR,
                perf.getBoolean(PERF_MOTION_BLUR, false));
        intent.putExtra(HashCityActivity.EXTRA_MODERN_SHADERS,
                perf.getBoolean(PERF_MODERN_SHADERS, false));
        intent.putExtra(HashCityActivity.EXTRA_SHADOW_SIZE,
                perf.getInt(PERF_SHADOW_SIZE, 256));
        intent.putExtra(HashCityActivity.EXTRA_REFLECTION_RES,
                perf.getString(PERF_REFLECTION_RES, "original"));
        intent.putExtra(HashCityActivity.EXTRA_DRAW_DIST,
                perf.getFloat(PERF_DRAW_DIST, 1.00f));
        intent.putExtra(HashCityActivity.EXTRA_TOUCH_CONTROLS,
                perf.getString(PERF_TOUCH_CONTROLS, "auto"));
        intent.putExtra(HashCityActivity.EXTRA_SONY_ENABLED,
                perf.getBoolean(PERF_SONY_FEATURES, true));
        startActivity(intent);
    }

    private void stopGameProcess() {
        ActivityManager manager = (ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
        if (manager == null) return;
        String gameProcess = getPackageName() + GAME_PROCESS_SUFFIX;
        for (int attempt = 0; attempt < 40; ++attempt) {
            boolean running = false;
            List<ActivityManager.RunningAppProcessInfo> processes = manager.getRunningAppProcesses();
            if (processes != null) {
                for (ActivityManager.RunningAppProcessInfo info : processes) {
                    if (gameProcess.equals(info.processName)) {
                        running = true;
                        android.os.Process.killProcess(info.pid);
                    }
                }
            }
            if (!running) return;
            try {
                Thread.sleep(50);
            } catch (InterruptedException e) {
                return;
            }
        }
        Log.w(TAG, "the previous game process did not exit in time");
    }

    // --------------------------------------------------------------- controls

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_UP) {
            switch (event.getKeyCode()) {
                case KeyEvent.KEYCODE_BUTTON_START:
                    play(false);
                    return true;
                case KeyEvent.KEYCODE_BUTTON_A: {
                    View focused = getCurrentFocus();
                    if (focused != null) focused.performClick();
                    return true;
                }
                case KeyEvent.KEYCODE_BUTTON_B:
                    if (Installer.running()) {
                        toast("The game is being installed.");
                    } else {
                        finish();
                    }
                    return true;
                default:
                    break;
            }
        } else if (event.getAction() == KeyEvent.ACTION_DOWN) {
            switch (event.getKeyCode()) {
                case KeyEvent.KEYCODE_BUTTON_START:
                case KeyEvent.KEYCODE_BUTTON_A:
                case KeyEvent.KEYCODE_BUTTON_B:
                    return true;
                default:
                    break;
            }
        }
        return super.dispatchKeyEvent(event);
    }

    // ---------------------------------------------------------------- helpers

    private void setBusy(boolean busy) {
        mBusy = busy;
        mPlay.setEnabled(!busy);
        mPlay.setAlpha(busy || (mInstallerReady && !mInstalled) ? 0.5f : 1f);
    }

    private void toast(String message) {
        android.widget.Toast.makeText(this, message, android.widget.Toast.LENGTH_LONG).show();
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

    private TextView text(String value, int sp, int colorRes) {
        TextView view = new TextView(this);
        view.setText(value);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color(colorRes));
        return view;
    }

    private Button button(String label, boolean primary) {
        Button button = new Button(this);
        button.setText(label);
        button.setAllCaps(false);
        button.setTextColor(primary ? Color.BLACK : color(R.color.picker_text));
        button.setTypeface(Typeface.DEFAULT_BOLD);
        button.setBackground(focusBackground(primary ? 0xFFE6E6E6 : 0xFF30363D));
        button.setFocusable(true);
        return button;
    }

    /** A rounded fill with a bright outline while focused, for gamepad navigation. */
    private StateListDrawable focusBackground(int fill) {
        GradientDrawable normal = rounded(fill, dp(8));
        GradientDrawable focused = rounded(fill, dp(8));
        focused.setStroke(dp(3), 0xFF3FA9F5);
        GradientDrawable pressed = rounded(fill == Color.TRANSPARENT ? 0x33FFFFFF : fill, dp(8));
        pressed.setStroke(dp(3), 0xFFFFFFFF);
        StateListDrawable states = new StateListDrawable();
        states.addState(new int[] {android.R.attr.state_pressed}, pressed);
        states.addState(new int[] {android.R.attr.state_focused}, focused);
        states.addState(new int[] {}, normal);
        return states;
    }

    private static GradientDrawable rounded(int fill, int radius) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(fill);
        drawable.setCornerRadius(radius);
        return drawable;
    }

    private LinearLayout.LayoutParams matchWrap(int topMargin) {
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        params.topMargin = topMargin;
        return params;
    }

    private int color(int res) {
        return getResources().getColor(res, getTheme());
    }

    private int dp(int value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    private static String join(String... parts) {
        StringBuilder out = new StringBuilder();
        for (String part : parts) {
            if (part == null || part.isEmpty()) continue;
            if (out.length() > 0) out.append(" | ");
            out.append(part);
        }
        return out.toString();
    }

    private static String readFirstLine(File file) {
        if (!file.isFile()) return null;
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line = reader.readLine();
            return line == null ? null : line.replace("﻿", "").trim();
        } catch (IOException e) {
            return null;
        }
    }

    private static void deleteRecursively(File file) {
        File[] children = file.listFiles();
        if (children != null) for (File child : children) deleteRecursively(child);
        //noinspection ResultOfMethodCallIgnored
        file.delete();
    }
}
