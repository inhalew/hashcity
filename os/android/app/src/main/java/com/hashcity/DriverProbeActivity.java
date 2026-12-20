package com.hashcity;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

import java.io.File;

/**
 * Isolated probe activity in {@code :probe} that initializes the selected
 * Vulkan driver via {@link DriverBridge} on a background thread and returns
 * the live driver status to {@link LauncherActivity}.
 */
public class DriverProbeActivity extends Activity {

    static final String EXTRA_PROBE_STATUS = "probe_status";
    static final String EXTRA_PROBE_REASON = "probe_reason";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        final Context appContext = getApplicationContext();
        final Intent launchIntent = getIntent();
        final Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> {
            File dataRoot = HashCityActivity.resolveDataRoot(appContext);
            String driverMode = HashCityActivity.configureDriverEnvironment(launchIntent, dataRoot);
            String status = DriverBridge.initialize(appContext, driverMode);
            String reason = DriverBridge.unusableReason(status);

            main.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                Intent result = new Intent();
                result.putExtra(EXTRA_PROBE_STATUS, status);
                if (reason != null) {
                    result.putExtra(EXTRA_PROBE_REASON, reason);
                }
                setResult(RESULT_OK, result);
                finish();
            });
        }, "DriverProbe").start();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        // Exit the isolated :probe process so subsequent "Test driver" taps load a fresh driver.
        android.os.Process.killProcess(android.os.Process.myPid());
    }
}
