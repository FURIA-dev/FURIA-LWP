package furia.lwp;

import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.service.wallpaper.WallpaperService;
import android.view.SurfaceHolder;

import java.io.File;

/**
 * FURIA-LWP: WipEout HD Fury's menu backdrop as a live wallpaper. Every Engine (the
 * picker's preview, the wallpaper, one per display) forwards its surface and
 * visibility to libfurialwp.so (android/jni/furia_lwp.cpp), which draws.
 * Platform APIs only.
 */
public class FuriaWallpaperService extends WallpaperService {
    static {
        System.loadLibrary("furialwp");
    }

    static native void nativeInit(AssetManager assets, String filesDir, String externalFilesDir, String stamp);
    static native long nativeCreate(boolean preview);
    static native void nativeSurfaceCreated(long engine, android.view.Surface surface);
    static native void nativeSurfaceChanged(long engine, int width, int height);
    static native void nativeSurfaceDestroyed(long engine);
    static native void nativeVisibility(long engine, boolean visible);
    static native void nativeDestroy(long engine);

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
        File ext = getExternalFilesDir(null);   // Android/data/furia.lwp/files: models/ goes there
        nativeInit(getAssets(), getFilesDir().getAbsolutePath(), ext != null ? ext.getAbsolutePath() : "", stamp);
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
        }

        @Override
        public void onDestroy() {
            nativeDestroy(handle);
            handle = 0;
            super.onDestroy();
        }
    }
}
