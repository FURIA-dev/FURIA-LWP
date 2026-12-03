package furia.lwp;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.os.Build;
import android.os.PowerManager;
import android.service.wallpaper.WallpaperService;
import android.view.SurfaceHolder;

/**
 * FURIA-LWP: WipEout HD Fury's menu backdrop as a live wallpaper. Every Engine (the
 * picker's preview, the wallpaper, one per display) forwards its surface and
 * visibility to libfurialwp.so (android/jni/furia_lwp.cpp), which draws. The
 * battery saver's state goes there too (a receiver registered at run time: no
 * permission). The settings screen (SettingsActivity) writes files/settings.ini and
 * calls settingsChanged. The model root: ModelFolder (the picked folder's mirror,
 * synced at the service's creation). The phone's output as the music source:
 * AudioCapture (visibility and the battery saver forwarded to it). Memory released at
 * deep idle or after the screen is off long enough: MemoryRelease. Platform APIs only.
 */
public class FuriaWallpaperService extends WallpaperService {
    static {
        System.loadLibrary("furialwp");
    }

    static native void nativeInit(AssetManager assets, String filesDir, String modelRoot, String stamp);
    // The model root (ModelFolder) is another, or files under it changed (a sync).
    static native void nativeModelsChanged(String modelRoot, boolean changed);
    static native long nativeCreate(boolean preview);
    static native void nativeSurfaceCreated(long engine, android.view.Surface surface);
    static native void nativeSurfaceChanged(long engine, int width, int height);
    static native void nativeSurfaceDestroyed(long engine);
    static native void nativeVisibility(long engine, boolean visible);
    static native void nativeDestroy(long engine);
    // settings.ini written: applied before the next frame (the screen runs in this process).
    static native void nativeSettingsChanged();
    static native void nativePowerSave(boolean on);
    // The whole renderer released (MemoryRelease); false if refused (an Engine visible) or none.
    static native boolean nativeReleaseRenderer(String why);
    // [music] source=pc: the Visualizer's waveform snapshots and its state (AudioCapture).
    static native void nativeAudioSnapshot(byte[] wave, int samplingRateMilliHz);
    static native void nativeAudioCapturing(boolean on, int captureSize, int samplingRateMilliHz, int captureRateMilliHz);

    /** settings.ini written: the wallpaper and the audio capture told. */
    static void settingsChanged(android.content.Context c) {
        nativeSettingsChanged();
        AudioCapture.settingsChanged(c);
    }
    // The settings screen's colour swatches (android/jni/furia_settings.cpp).
    static native float[] nativeGameColours(AssetManager assets, String cacheDir);
    static native float[] nativeResolveColours(float[] game, int mode, float hue, float[] custom);
    static native float[] nativeHsv(float[] rgb);

    private BroadcastReceiver powerSave;
    private MemoryRelease memory;

    @Override
    public void onCreate() {
        super.onCreate();
        // The install time tells the native side when to copy assets/data again.
        String stamp = "0";
        try {
            stamp = Long.toString(getPackageManager().getPackageInfo(getPackageName(), 0).lastUpdateTime);
        } catch (PackageManager.NameNotFoundException e) {
            // keep "0": the data is then compared by size only
        }
        // The model root as it stands (no copy made here); then the picked folder
        // mirrored and the root resolved again on a background thread (ModelFolder).
        String root = ModelFolder.root(this, false).getAbsolutePath();
        ModelFolder.rootSent(root);
        nativeInit(getAssets(), getFilesDir().getAbsolutePath(), root, stamp);
        ModelFolder.sync(this, null);
        AudioCapture.start(this);
        final PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
        powerSave = new BroadcastReceiver() {
            @Override
            public void onReceive(Context c, Intent i) {
                nativePowerSave(pm.isPowerSaveMode());
                AudioCapture.powerSave(pm.isPowerSaveMode());
            }
        };
        IntentFilter f = new IntentFilter(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(powerSave, f, Context.RECEIVER_NOT_EXPORTED);
        else registerReceiver(powerSave, f);
        nativePowerSave(pm.isPowerSaveMode());
        AudioCapture.powerSave(pm.isPowerSaveMode());
        memory = new MemoryRelease(this);
        memory.start();
    }

    @Override
    public void onDestroy() {
        if (powerSave != null) unregisterReceiver(powerSave);
        powerSave = null;
        if (memory != null) memory.stop();
        memory = null;
        AudioCapture.stop();
        super.onDestroy();
    }

    @Override
    public Engine onCreateEngine() {
        return new FuriaEngine();
    }

    class FuriaEngine extends Engine {
        private long handle;

        @Override
        public void onCreate(SurfaceHolder holder) {
            super.onCreate(holder);
            setTouchEventsEnabled(false);
            setOffsetNotificationsEnabled(false);
            handle = nativeCreate(isPreview());
        }

        @Override
        public void onSurfaceCreated(SurfaceHolder holder) {
            super.onSurfaceCreated(holder);
            nativeSurfaceCreated(handle, holder.getSurface());
        }

        @Override
        public void onSurfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            super.onSurfaceChanged(holder, format, width, height);
            nativeSurfaceChanged(handle, width, height);
        }

        @Override
        public void onSurfaceDestroyed(SurfaceHolder holder) {
            // Returns once the native side has let go of the surface.
            nativeSurfaceDestroyed(handle);
            super.onSurfaceDestroyed(holder);
        }

        @Override
        public void onVisibilityChanged(boolean visible) {
            nativeVisibility(handle, visible);
            AudioCapture.visibility(System.identityHashCode(this), visible);
        }

        @Override
        public void onDestroy() {
            AudioCapture.visibility(System.identityHashCode(this), false);
            nativeDestroy(handle);
            handle = 0;
            super.onDestroy();
        }
    }
}
