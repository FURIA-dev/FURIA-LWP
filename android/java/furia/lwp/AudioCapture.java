package furia.lwp;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioManager;
import android.media.audiofx.Visualizer;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;

import java.io.File;
import java.util.HashSet;
import java.util.Set;

/**
 * [music] source=pc on the phone: its own output, read by a Visualizer on the output mix
 * (session 0), handed to the native analyser (furia_audio.h) as waveform snapshots.
 *
 * The Visualizer exists only while all of these hold, and is released as soon as one does
 * not: the source chosen and [effects] music on; RECORD_AUDIO granted; an Engine visible;
 * not held by the battery saver pause; AudioManager.isMusicActive(). Music-active is asked
 * once a second, and only while the first four hold (never while hidden). Everything runs
 * on one thread ("furia-audio"), whose looper also receives the snapshots.
 *
 * Capture: the largest capture size and the highest rate the device reports, waveform only
 * (8-bit mono), scaling NORMALIZED (the level independent of the volume; the normaliser
 * after the analyser is scale invariant per band). The peak / RMS measurement is not used:
 * the bands need the spectrum, which the waveform gives.
 *
 * Permission revoked while the source is chosen: the setting goes back to the menu theme
 * (written, the wallpaper told).
 */
final class AudioCapture {
    private static final String TAG = "FURIA-LWP";
    private static final long POLL_MS = 1000, RETRY_MS = 10000, SETTLE_MS = 200;

    private static HandlerThread thread;
    private static Handler h;
    private static Context app;
    private static final Set<Integer> visible = new HashSet<>();   // the visible Engines (main thread writes, posted)
    private static boolean chosen, saverHold, powerSave;
    private static Visualizer vis;
    private static long retryAt;
    private static final Runnable poll = AudioCapture::poll;

    /** The service started: the thread, and the settings read. */
    static synchronized void start(Context c) {
        app = c.getApplicationContext();
        if (thread == null) {
            thread = new HandlerThread("furia-audio");
            thread.start();
            h = new Handler(thread.getLooper());
        }
        settingsChanged(app);
    }

    /** The service ends: no capture, the thread gone. */
    static synchronized void stop() {
        if (thread == null) return;
        final HandlerThread t = thread;
        h.post(() -> { release(); visible.clear(); t.quitSafely(); });
        thread = null;
        h = null;
    }

    static boolean granted(Context c) {
        return c.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }

    /** The source is pc but the permission is gone: back to the menu theme, written and the
     *  wallpaper told. True if it did. Any thread. */
    static boolean enforce(Context c) {
        File f = new File(c.getFilesDir(), "settings.ini");
        Settings s = Settings.load(f);
        if (s.music != Settings.MUSIC_PC || granted(c)) return false;
        s.music = Settings.MUSIC_MENU;
        s.save(f);
        Log.i(TAG, "audio: the record audio permission is gone: music source back to the menu theme");
        FuriaWallpaperService.nativeSettingsChanged();
        return true;
    }

    /** settings.ini written (the screen) or the service started: chosen or not again. */
    static synchronized void settingsChanged(Context c) {
        if (h == null) return;   // no wallpaper running: read at its start
        final Context a = c.getApplicationContext();
        h.post(() -> {
            enforce(a);
            Settings s = Settings.load(new File(a.getFilesDir(), "settings.ini"));
            chosen = s.music == Settings.MUSIC_PC && s.fx("music");
            saverHold = s.pauseSaver;
            retryAt = 0;
            update();
        });
    }

    static synchronized void visibility(final int engine, final boolean on) {
        if (h == null) return;
        h.post(() -> {
            if (on) visible.add(engine); else visible.remove(engine);
            update();
        });
    }

    static synchronized void powerSave(final boolean on) {
        if (h == null) return;
        h.post(() -> { powerSave = on; update(); });
    }

    // ---- the audio thread -------------------------------------------------------------

    private static boolean wanted() {
        return chosen && !visible.isEmpty() && !(saverHold && powerSave) && app != null && granted(app);
    }

    /** A condition changed: released at once when one fails; when they all hold, the first
     *  poll (which creates the Visualizer if music plays) after SETTLE_MS, so the Engines'
     *  visible / hidden flips at the service's start make no capture (each change here
     *  cancels the pending poll and starts the wait again). Already capturing: polled now. */
    private static void update() {
        h.removeCallbacks(poll);
        if (!wanted()) { release(); return; }
        if (vis != null) poll();
        else h.postDelayed(poll, SETTLE_MS);
    }

    private static void poll() {
        if (!wanted()) { release(); return; }
        AudioManager am = (AudioManager) app.getSystemService(Context.AUDIO_SERVICE);
        if (am != null && am.isMusicActive()) {
            if (vis == null && SystemClock.uptimeMillis() >= retryAt) create();
        } else release();
        h.postDelayed(poll, POLL_MS);
    }

    private static void create() {
        Visualizer v = null;
        try {
            v = new Visualizer(0);
            v.setEnabled(false);
            int size = Visualizer.getCaptureSizeRange()[1];
            v.setCaptureSize(size);
            v.setScalingMode(Visualizer.SCALING_MODE_NORMALIZED);
            int rate = Visualizer.getMaxCaptureRate();
            int st = v.setDataCaptureListener(new Visualizer.OnDataCaptureListener() {
                @Override
                public void onWaveFormDataCapture(Visualizer x, byte[] wave, int samplingRate) {
                    if (x == vis) FuriaWallpaperService.nativeAudioSnapshot(wave, samplingRate);
                }

                @Override
                public void onFftDataCapture(Visualizer x, byte[] fft, int samplingRate) { }
            }, rate, true, false);
            if (st != Visualizer.SUCCESS) throw new IllegalStateException("setDataCaptureListener " + st);
            if (v.setEnabled(true) != Visualizer.SUCCESS) throw new IllegalStateException("setEnabled");
            vis = v;
            FuriaWallpaperService.nativeAudioCapturing(true, v.getCaptureSize(), v.getSamplingRate(), rate);
        } catch (RuntimeException e) {   // no permission after all, no effect engine, the output busy
            Log.e(TAG, "audio: no Visualizer on the output mix (" + e + "); tried again in " + RETRY_MS / 1000 + " s");
            if (v != null) v.release();
            retryAt = SystemClock.uptimeMillis() + RETRY_MS;
        }
    }

    private static void release() {
        if (vis == null) return;
        Visualizer v = vis;
        vis = null;
        try { v.setEnabled(false); } catch (RuntimeException e) { /* releasing anyway */ }
        v.release();
        FuriaWallpaperService.nativeAudioCapturing(false, 0, 0, 0);
    }
}
