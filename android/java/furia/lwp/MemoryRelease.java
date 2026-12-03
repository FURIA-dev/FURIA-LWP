package furia.lwp;

import android.app.AlarmManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;

/**
 * Releases the whole renderer (FuriaWallpaperService.nativeReleaseRenderer: about 400 MB)
 * when the phone enters deep idle, or when the screen has been off for [android]
 * free_after_minutes, whichever comes first. The native side refuses while an Engine is
 * visible, and builds the renderer again when one is shown (about a second, the start
 * effect).
 *
 * The timer is a non-wakeup AlarmManager ELAPSED_REALTIME alarm with a listener (API 24,
 * no permission, no PendingIntent): it never wakes the phone and holds no wakelock; an
 * alarm due while the phone sleeps is delivered when it is next awake, which is when the
 * memory matters again. Screen off / on and deep idle come through receivers registered
 * at run time; screen on cancels the alarm. The period is read at each screen off, so a
 * change made while the screen is on applies to the next one. Test hook: files/prof.txt
 * free_after_seconds=N replaces the minutes.
 */
final class MemoryRelease {
    private static final String TAG = "FURIA-LWP";
    private final Context c;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final PowerManager pm;
    private final AlarmManager am;
    private BroadcastReceiver rx;
    private boolean armed;
    private int armedMinutes, armedSeconds;
    private final AlarmManager.OnAlarmListener due = () -> {
        armed = false;
        release(armedSeconds > 0 ? "screen off " + armedSeconds + " s (free_after_seconds)" : "screen off " + armedMinutes + " min");
    };

    MemoryRelease(Context ctx) {
        c = ctx.getApplicationContext();
        pm = (PowerManager) c.getSystemService(Context.POWER_SERVICE);
        am = (AlarmManager) c.getSystemService(Context.ALARM_SERVICE);
    }

    void start() {
        rx = new BroadcastReceiver() {
            @Override
            public void onReceive(Context x, Intent i) {
                String a = i.getAction();
                if (Intent.ACTION_SCREEN_OFF.equals(a)) arm();
                else if (Intent.ACTION_SCREEN_ON.equals(a)) disarm();
                else if (PowerManager.ACTION_DEVICE_IDLE_MODE_CHANGED.equals(a) && pm.isDeviceIdleMode()) release("deep idle");
            }
        };
        IntentFilter f = new IntentFilter(Intent.ACTION_SCREEN_OFF);
        f.addAction(Intent.ACTION_SCREEN_ON);
        f.addAction(PowerManager.ACTION_DEVICE_IDLE_MODE_CHANGED);
        if (Build.VERSION.SDK_INT >= 33) c.registerReceiver(rx, f, Context.RECEIVER_NOT_EXPORTED);
        else c.registerReceiver(rx, f);
        if (!pm.isInteractive()) arm();   // started with the screen off (an update, a restart)
    }

    void stop() {
        disarm();
        if (rx != null) c.unregisterReceiver(rx);
        rx = null;
    }

    private void arm() {
        disarm();
        Settings s = Settings.load(new File(c.getFilesDir(), "settings.ini"));
        armedMinutes = s.freeAfterMinutes;
        armedSeconds = testSeconds();
        long ms = armedSeconds > 0 ? armedSeconds * 1000L : armedMinutes * 60000L;
        am.set(AlarmManager.ELAPSED_REALTIME, SystemClock.elapsedRealtime() + ms, "furia-lwp:free-memory", due, main);
        armed = true;
        Log.i(TAG, "memory: screen off: the renderer is released after " + (armedSeconds > 0 ? armedSeconds + " s (free_after_seconds)" : armedMinutes + " min")
                + " off, or at deep idle first (non-wakeup alarm)");
    }

    private void disarm() {
        if (!armed) return;
        am.cancel(due);
        armed = false;
        Log.i(TAG, "memory: screen on: the release timer cancelled");
    }

    private void release(final String why) {
        new Thread(() -> FuriaWallpaperService.nativeReleaseRenderer(why), "furia-release").start();
    }

    /** files/prof.txt free_after_seconds=N (a test hook), else 0. */
    private int testSeconds() {
        File f = new File(c.getFilesDir(), "prof.txt");
        if (!f.exists()) return 0;
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            for (String l; (l = r.readLine()) != null; ) {
                l = l.trim();
                if (l.startsWith("free_after_seconds=")) {
                    try { return Math.max(0, Integer.parseInt(l.substring(19).trim())); } catch (NumberFormatException e) { return 0; }
                }
            }
        } catch (IOException e) { /* none */ }
        return 0;
    }
}
