package furia.lwp;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.app.WallpaperInfo;
import android.app.WallpaperManager;
import android.content.ActivityNotFoundException;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.res.ColorStateList;
import android.content.res.TypedArray;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.ImageButton;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

/**
 * The settings screen: the Windows build's settings window and tray (src/settings_window.cpp,
 * src/wallpaper_main.cpp) as one scrolling list of platform widgets, plus the Android-only
 * rows (set as wallpaper, app icon, battery saver, version). Reached from the launcher (the
 * alias .Launcher), from the live wallpaper preview's settings button and from the system's
 * app info. No Apply: every change is written to files/settings.ini at once (Settings) and
 * the wallpaper told (FuriaWallpaperService.settingsChanged); it takes the change
 * before its next frame, i.e. when it is shown again. Every text: res/values/strings.xml.
 * The model folder (ModelFolder): the dialog to pick it (at the first start, and from its
 * row), the tree shown from the root the wallpaper reads, refreshed when a sync ends.
 * Widgets take the theme's accent (res/values*: the system's). Only a switch or box itself
 * toggles; a row's text does not.
 */
public class SettingsActivity extends Activity {
    // settings_window.cpp kHoldSteps, kWaitSteps (seconds; 0 the game's).
    static final int[] HOLD_STEPS = { 0, 5, 10, 15, 20, 30, 45, 60, 90, 120, 180, 240, 300, 420, 600 };
    static final int[] WAIT_STEPS = { 0, 10, 15, 20, 30, 45, 60, 90, 120, 180, 300, 600 };

    private Settings s;
    private File file;
    private LinearLayout list;
    private ScrollView scroll;
    private TextView wallpaperState;
    private float[] gameColours;   // the envsettings' particle and ramp colours (linear), or null
    private View[] hueSwatch = new View[2], customSwatch = new View[2];
    private SeekBar hueBar;
    private TextView hueValue;
    private final List<View> hueRows = new ArrayList<>(), customRows = new ArrayList<>();
    // The model folder dialog: the folder picked in it (not yet confirmed), its path line.
    private static final int REQ_TREE = 1;
    private AlertDialog folderDialog;
    private Uri candidate;
    private TextView folderPath;
    private boolean resumed;
    // The music source "Audio playing on this phone": RECORD_AUDIO asked for at least once
    // (SharedPreferences), which tells a permanent denial from never asked.
    private static final int REQ_AUDIO = 2;
    private static final String KEY_AUDIO_ASKED = "audio_asked";

    // ---- life cycle ---------------------------------------------------------------------

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setTitle(R.string.settings_title);
        file = new File(getFilesDir(), "settings.ini");
        scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.setClipToPadding(false);
        list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        int p = dp(16);
        list.setPadding(p, p, p, p);
        scroll.addView(list, new ScrollView.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        // Edge to edge (targetSdk 35+): the system bars' insets as padding.
        scroll.setOnApplyWindowInsetsListener((v, in) -> {
            v.setPadding(in.getSystemWindowInsetLeft(), in.getSystemWindowInsetTop(), in.getSystemWindowInsetRight(),
                    in.getSystemWindowInsetBottom());
            return in.consumeSystemWindowInsets();
        });
        setContentView(scroll);
        try {
            gameColours = FuriaWallpaperService.nativeGameColours(getAssets(), getCacheDir().getAbsolutePath());
        } catch (Throwable t) {
            gameColours = null;
        }
        if (saved != null) {
            candidate = saved.getParcelable("candidate");
            if (saved.getBoolean("folder_dialog")) showFolderDialog();
        } else if (ModelFolder.tree(this) == null) showFolderDialog();   // until a folder is confirmed
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putParcelable("candidate", candidate);
        out.putBoolean("folder_dialog", folderDialog != null && folderDialog.isShowing());
    }

    @Override
    protected void onDestroy() {
        if (folderDialog != null) {
            folderDialog.setOnCancelListener(null);   // gone with the activity, to come back with it
            folderDialog.dismiss();
        }
        super.onDestroy();
    }

    @Override
    protected void onPause() {
        resumed = false;
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        // Read again and the models folder scanned again each time the screen shows.
        // The phone's output chosen but the permission revoked: back to the menu theme.
        if (AudioCapture.enforce(this)) AudioCapture.settingsChanged(this);
        s = Settings.load(file);
        resumed = true;
        rebuild();
        // The picked folder mirrored again; the tree shown anew if anything differs.
        ModelFolder.sync(this, this::synced);
    }

    private void rebuild() {
        final int y = scroll.getScrollY();
        build();
        scroll.post(() -> scroll.scrollTo(0, y));
    }

    private void synced(boolean differs) {
        if (differs && resumed && !isFinishing() && !isDestroyed()) rebuild();
    }

    /** Writes the settings and tells the wallpaper. */
    private void commit() {
        s.save(file);
        FuriaWallpaperService.settingsChanged(this);
    }

    // ---- the list -----------------------------------------------------------------------

    private void build() {
        list.removeAllViews();
        hueRows.clear();
        customRows.clear();
        TextView title = new TextView(this);
        title.setText(R.string.settings_title);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        title.setPadding(0, dp(8), 0, dp(8));
        list.addView(title);

        header(R.string.sec_wallpaper);
        Button set = new Button(this);
        set.setText(R.string.set_wallpaper);
        set.setOnClickListener(v -> setWallpaper());
        LinearLayout row = row();
        row.addView(set, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        row.addView(info(R.string.info_set_wallpaper));
        list.addView(row);
        wallpaperState = note("");
        showWallpaperState();
        switchRow(R.string.show_icon, R.string.info_show_icon, iconShown(), this::showIcon);
        // Since Android 10 a launcher shows an icon for any app declaring a permission
        // (RECORD_AUDIO, for the phone's output): hiding no longer works there.
        if (Build.VERSION.SDK_INT >= 29) note(getString(R.string.show_icon_note));
        switchRow(R.string.pause_saver, R.string.info_pause_saver, s.pauseSaver, on -> { s.pauseSaver = on; commit(); });
        int fi = 3;
        for (int k = 0; k < Settings.FREE_AFTER.length; k++) if (Settings.FREE_AFTER[k] == s.freeAfterMinutes) fi = k;
        radioRow(R.string.free_after, R.string.info_free_after, new int[] { R.string.free_5, R.string.free_10, R.string.free_15, R.string.free_30, R.string.free_45, R.string.free_60 },
                fi, i -> { s.freeAfterMinutes = Settings.FREE_AFTER[i]; commit(); });

        header(R.string.sec_display);
        final int[] resVals = { 0, 720, 1080, 1440, 2160 };
        int ri = 1;   // default 720p
        for (int k = 0; k < resVals.length; k++) if (resVals[k] == s.res) ri = k;
        radioRow(R.string.resolution, R.string.info_resolution,
                new int[] { R.string.res_auto, R.string.res_720, R.string.res_1080, R.string.res_1440, R.string.res_2160 },
                ri, i -> { s.res = resVals[i]; commit(); });
        switchRow(R.string.glitch, R.string.info_glitch, s.glitch, on -> { s.glitch = on; commit(); });
        fxRow("start_effect", R.string.start_effect, R.string.info_start_effect);

        header(R.string.sec_music);
        fxRow("music", R.string.music, R.string.info_music);
        musicSourceRow();
        responseRow();
        fxRow("particle_pulse", R.string.particle_pulse, R.string.info_particle_pulse);
        fxRow("glow_pulse", R.string.glow_pulse, R.string.info_glow_pulse);
        fxRow("wave", R.string.wave, R.string.info_wave);
        fxRow("start_pulse", R.string.start_pulse, R.string.info_start_pulse);

        header(R.string.sec_particles);
        fxRow("colour_ramp", R.string.colour_ramp, R.string.info_colour_ramp);
        fxRow("fog", R.string.fog, R.string.info_fog);
        fxRow("dof", R.string.dof, R.string.info_dof);

        header(R.string.sec_camera);
        fxRow("camera_motion", R.string.camera_motion, R.string.info_camera_motion);
        fxRow("paths_static", R.string.paths_static, R.string.info_paths);
        fxRow("paths_morph", R.string.paths_morph, R.string.info_paths);
        fxRow("paths_dynamic", R.string.paths_dynamic, R.string.info_paths);

        header(R.string.sec_post);
        fxRow("trail", R.string.trail, R.string.info_trail);
        fxRow("glow", R.string.glow, R.string.info_glow);
        fxRow("band", R.string.band, R.string.info_band);
        fxRow("scanlines", R.string.scanlines, R.string.info_scanlines);
        fxRow("bloom", R.string.bloom, R.string.info_bloom);
        fxRow("exposure", R.string.exposure, R.string.info_exposure);
        note(getString(R.string.post_note));

        header(R.string.sec_models);
        buildModels();
        seekRow(R.string.hold, R.string.info_hold, HOLD_STEPS, s.hold, v -> { s.hold = v; commit(); });
        seekRow(R.string.morph_wait, R.string.info_morph_wait, WAIT_STEPS, s.morphWait, v -> { s.morphWait = v; commit(); });

        header(R.string.sec_colours);
        buildColours();

        header(R.string.sec_other);
        folderRow();
        Button def = new Button(this);
        def.setText(R.string.restore_defaults);
        def.setOnClickListener(v -> new AlertDialog.Builder(this).setMessage(R.string.restore_confirm)
                .setPositiveButton(R.string.restore_do, (d, w) -> {
                    s.restoreGame();
                    commit();
                    build();
                })
                .setNegativeButton(R.string.cancel, null).show());
        row = row();
        row.addView(def, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        row.addView(info(R.string.info_restore_defaults));
        list.addView(row);
        String name = "?";
        int code = 0;
        try {
            PackageInfo pi = getPackageManager().getPackageInfo(getPackageName(), 0);
            name = pi.versionName;
            code = pi.versionCode;
        } catch (PackageManager.NameNotFoundException e) { /* "?" */ }
        Button credits = new Button(this);
        credits.setText(R.string.credits);
        credits.setOnClickListener(v -> new AlertDialog.Builder(this).setTitle(R.string.credits)
                .setMessage(R.string.credits_text).setPositiveButton(R.string.ok, null).show());
        row = row();
        row.addView(credits, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        list.addView(row);
        note(getString(R.string.version, name, code));
    }

    // ---- rows -------------------------------------------------------------------------

    interface Bool { void set(boolean on); }
    interface Int { void set(int i); }
    interface Secs { void set(float sec); }

    private int dp(float v) {
        return (int) (v * getResources().getDisplayMetrics().density + 0.5f);
    }

    private int themeColour(int attr) {
        TypedArray a = obtainStyledAttributes(new int[] { attr });
        int c = a.getColor(0, Color.GRAY);
        a.recycle();
        return c;
    }

    private LinearLayout row() {
        LinearLayout r = new LinearLayout(this);
        r.setOrientation(LinearLayout.HORIZONTAL);
        r.setGravity(Gravity.CENTER_VERTICAL);
        r.setMinimumHeight(dp(48));
        return r;
    }

    private void header(int text) {
        View line = new View(this);
        TypedArray a = obtainStyledAttributes(new int[] { android.R.attr.listDivider });
        Drawable d = a.getDrawable(0);
        a.recycle();
        if (d != null) line.setBackground(d);
        else line.setBackgroundColor((themeColour(android.R.attr.textColorSecondary) & 0x00FFFFFF) | 0x33000000);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                Math.max(1, d != null && d.getIntrinsicHeight() > 0 ? d.getIntrinsicHeight() : dp(1)));
        lp.topMargin = dp(16);
        list.addView(line, lp);
        TextView t = new TextView(this);
        t.setText(text);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(themeColour(android.R.attr.colorAccent));
        t.setPadding(0, dp(8), 0, dp(4));
        list.addView(t);
    }

    private TextView label(int text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        t.setTextColor(themeColour(android.R.attr.textColorPrimary));
        return t;
    }

    private TextView note(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextColor(themeColour(android.R.attr.textColorSecondary));
        t.setPadding(0, dp(2), 0, dp(6));
        list.addView(t);
        return t;
    }

    /** The (i) button: the text in a dialog with one button. */
    private View info(final int text) {
        ImageButton b = new ImageButton(this);
        b.setImageResource(android.R.drawable.ic_menu_info_details);
        b.setImageTintList(ColorStateList.valueOf(themeColour(android.R.attr.textColorSecondary)));
        TypedValue tv = new TypedValue();
        getTheme().resolveAttribute(android.R.attr.selectableItemBackgroundBorderless, tv, true);
        b.setBackgroundResource(tv.resourceId);
        b.setContentDescription(getString(R.string.info));
        b.setOnClickListener(v -> new AlertDialog.Builder(this).setMessage(text).setPositiveButton(R.string.ok, null).show());
        b.setLayoutParams(new LinearLayout.LayoutParams(dp(44), dp(44)));
        return b;
    }

    private Switch switchRow(int text, int infoText, boolean on, Bool change) {
        LinearLayout r = row();
        r.addView(label(text), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (infoText != 0) r.addView(info(infoText));
        Switch sw = new Switch(this);
        sw.setChecked(on);
        sw.setContentDescription(getString(text));
        sw.setOnCheckedChangeListener((b, c) -> change.set(c));
        r.addView(sw);   // only the switch toggles, not the row's text
        list.addView(r);
        return sw;
    }

    private void fxRow(final String key, int text, int infoText) {
        switchRow(text, infoText, s.fx(key), on -> { s.setFx(key, on); commit(); });
    }

    private RadioGroup radioRow(int text, int infoText, int[] options, int checked, Int change) {
        LinearLayout r = row();
        r.addView(label(text), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (infoText != 0) r.addView(info(infoText));
        list.addView(r);
        RadioGroup g = new RadioGroup(this);
        g.setPadding(dp(8), 0, 0, 0);
        for (int i = 0; i < options.length; i++) {
            RadioButton b = new RadioButton(this);
            b.setId(View.generateViewId());
            b.setText(options[i]);
            g.addView(b);
            if (i == checked) b.setChecked(true);
        }
        g.setOnCheckedChangeListener((grp, id) -> {
            for (int i = 0; i < grp.getChildCount(); i++) if (grp.getChildAt(i).getId() == id) change.set(i);
        });
        list.addView(g);
        return g;
    }

    /** settings_window.cpp hold_text. */
    private String secondsText(int sec) {
        if (sec <= 0) return getString(R.string.value_game);
        if (sec < 60) return getString(R.string.value_s, sec);
        return sec % 60 != 0 ? getString(R.string.value_min_s, sec / 60, sec % 60) : getString(R.string.value_min, sec / 60);
    }

    /** settings_window.cpp hold_step / wait_step: the nearest step. */
    static int nearest(int[] steps, float sec) {
        int best = 0;
        for (int i = 1; i < steps.length; i++) if (Math.abs(steps[i] - sec) < Math.abs(steps[best] - sec)) best = i;
        return best;
    }

    private void seekRow(int text, int infoText, final int[] steps, float value, final Secs change) {
        LinearLayout r = row();
        r.addView(label(text), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        final TextView val = label(R.string.value_game);
        r.addView(val);
        r.addView(info(infoText));
        list.addView(r);
        SeekBar b = new SeekBar(this);
        b.setMax(steps.length - 1);
        b.setProgress(nearest(steps, value));
        b.setContentDescription(getString(text));
        val.setText(secondsText(steps[b.getProgress()]));
        b.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int p, boolean user) { val.setText(secondsText(steps[p])); }
            @Override public void onStartTrackingTouch(SeekBar sb) { }
            @Override public void onStopTrackingTouch(SeekBar sb) { change.set(steps[sb.getProgress()]); }
        });
        list.addView(b);
    }

    // ---- the music source ---------------------------------------------------------------

    private static final int[] MUSIC_OF = { Settings.MUSIC_MENU, Settings.MUSIC_PC, Settings.MUSIC_NONE };

    private boolean audioGranted() {
        return checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }

    /** Denied for good: asked before, not granted, and the system would not show its prompt
     *  with a reason (shouldShowRequestPermissionRationale false after a request). */
    private boolean audioDenied() {
        return !audioGranted() && getSharedPreferences(ModelFolder.PREFS, MODE_PRIVATE).getBoolean(KEY_AUDIO_ASKED, false)
                && !shouldShowRequestPermissionRationale(Manifest.permission.RECORD_AUDIO);
    }

    /** Menu theme, Audio playing on this phone, None. The second needs RECORD_AUDIO: granted,
     *  it is chosen at once; else the popup (Cancel: the previous choice; Request permission:
     *  the system's prompt, onRequestPermissionsResult). Denied for good: greyed, with a
     *  line under it; a tap asks the system again (it shows its prompt only if the
     *  permission was reset), so the option comes back without our state to clear. */
    private void musicSourceRow() {
        final int at = s.music == Settings.MUSIC_PC ? 1 : s.music == Settings.MUSIC_NONE ? 2 : 0;
        final RadioGroup g = radioRow(R.string.music_source, R.string.info_music_source,
                new int[] { R.string.music_menu, R.string.music_phone, R.string.music_none }, at, i -> { });
        final boolean denied = audioDenied();
        if (denied) {
            g.getChildAt(1).setAlpha(0.4f);
            TextView t = note(getString(R.string.audio_denied));
            t.setPadding(dp(40), 0, 0, dp(6));
        }
        final int[] shown = { at };
        final boolean[] quiet = { false };
        g.setOnCheckedChangeListener((grp, id) -> {
            if (quiet[0]) return;
            int i = 0;
            for (int k = 0; k < grp.getChildCount(); k++) if (grp.getChildAt(k).getId() == id) i = k;
            if (MUSIC_OF[i] == Settings.MUSIC_PC && !audioGranted()) {
                quiet[0] = true;   // the previous choice back until the permission is there
                grp.check(grp.getChildAt(shown[0]).getId());
                quiet[0] = false;
                if (denied) requestAudio();
                else new AlertDialog.Builder(this).setTitle(R.string.music_phone).setMessage(R.string.audio_popup)
                        .setNegativeButton(R.string.cancel, null)
                        .setPositiveButton(R.string.audio_request, (d, w) -> requestAudio()).show();
                return;
            }
            shown[0] = i;
            s.music = MUSIC_OF[i];
            commit();
            showResponseEnabled();
        });
    }

    private View responseHead;
    private SeekBar responseBar;

    /** settings_window.cpp's "PC audio response" slider (G_MUSIC): 1.0..4.0 in steps of
     *  0.1 (positions 10..40, /10), shown as "%d.%d", default 2.0 ([music] pc_response;
     *  a stored value outside clamped for display, as show_view). Enabled only while the
     *  source is the phone's audio (Windows leaves it enabled). Applied in place. */
    private void responseRow() {
        LinearLayout r = row();
        r.addView(label(R.string.pc_response), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        final TextView val = label(R.string.pc_response);
        r.addView(val);
        r.addView(info(R.string.info_pc_response));
        list.addView(r);
        final SeekBar b = new SeekBar(this);
        b.setMax(30);   // positions 10..40
        int p = (int) (s.pcResponse * 10.0f + 0.5f);
        p = p < 10 ? 10 : p > 40 ? 40 : p;
        b.setProgress(p - 10);
        b.setContentDescription(getString(R.string.pc_response));
        final Runnable show = () -> {
            int q = b.getProgress() + 10;
            val.setText(String.format(Locale.ROOT, "%d.%d", q / 10, q % 10));
        };
        show.run();
        b.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int x, boolean user) { show.run(); }
            @Override public void onStartTrackingTouch(SeekBar sb) { }
            @Override public void onStopTrackingTouch(SeekBar sb) { s.pcResponse = (sb.getProgress() + 10) / 10.0f; commit(); }
        });
        list.addView(b);
        responseHead = r;
        responseBar = b;
        showResponseEnabled();
    }

    private void showResponseEnabled() {
        boolean on = s.music == Settings.MUSIC_PC;
        setEnabledAll(responseHead, on);
        setEnabledAll(responseBar, on);
    }

    private void requestAudio() {
        getSharedPreferences(ModelFolder.PREFS, MODE_PRIVATE).edit().putBoolean(KEY_AUDIO_ASKED, true).commit();
        requestPermissions(new String[] { Manifest.permission.RECORD_AUDIO }, REQ_AUDIO);
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] perms, int[] results) {
        super.onRequestPermissionsResult(req, perms, results);
        if (req != REQ_AUDIO) return;
        if (results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED) {   // denied: the previous choice stays
            s.music = Settings.MUSIC_PC;
            commit();
        }
        if (resumed) rebuild();   // else onResume rebuilds
    }

    // ---- the wallpaper rows -------------------------------------------------------------

    private ComponentName service() { return new ComponentName(this, FuriaWallpaperService.class); }
    private ComponentName launcher() { return new ComponentName(getPackageName(), getPackageName() + ".Launcher"); }

    private static boolean ours(WallpaperInfo w, ComponentName c) {
        return w != null && c.equals(w.getComponent());
    }

    private void showWallpaperState() {
        WallpaperManager wm = WallpaperManager.getInstance(this);
        boolean home = false, lock = false;
        try {
            home = ours(wm.getWallpaperInfo(), service());
            if (Build.VERSION.SDK_INT >= 34) lock = ours(wm.getWallpaperInfo(WallpaperManager.FLAG_LOCK), service());
        } catch (RuntimeException e) { /* not readable: "not current" */ }
        wallpaperState.setText(home && lock ? R.string.wallpaper_current_lock : home ? R.string.wallpaper_current : R.string.wallpaper_not_current);
    }

    /** The live wallpaper preview of our service; else the live wallpaper chooser; else a message. */
    private void setWallpaper() {
        Intent i = new Intent(WallpaperManager.ACTION_CHANGE_LIVE_WALLPAPER);
        i.putExtra(WallpaperManager.EXTRA_LIVE_WALLPAPER_COMPONENT, service());
        try {
            startActivity(i);
            return;
        } catch (ActivityNotFoundException | SecurityException e) { /* next */ }
        try {
            startActivity(new Intent(WallpaperManager.ACTION_LIVE_WALLPAPER_CHOOSER));
            return;
        } catch (ActivityNotFoundException | SecurityException e) { /* next */ }
        new AlertDialog.Builder(this).setMessage(R.string.wallpaper_no_preview).setPositiveButton(R.string.ok, null).show();
    }

    private boolean iconShown() {
        return getPackageManager().getComponentEnabledSetting(launcher()) != PackageManager.COMPONENT_ENABLED_STATE_DISABLED;
    }

    private void showIcon(boolean on) {
        getPackageManager().setComponentEnabledSetting(launcher(),
                on ? PackageManager.COMPONENT_ENABLED_STATE_DEFAULT : PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
                PackageManager.DONT_KILL_APP);
    }

    // ---- the models ---------------------------------------------------------------------

    /** A folder of the models dir's top level (or "" for its own files) and its model files. */
    static final class Group {
        String rel;                                  // "" or the folder's name
        final List<String> files = new ArrayList<>();   // relative to the root, '/' between parts, with .points2
    }

    /** As Explorer sorts (fury_models.cpp): without case, digit runs as numbers. */
    static final Comparator<String> NATURAL = (a, b) -> {
        int i = 0, j = 0;
        while (i < a.length() && j < b.length()) {
            char x = a.charAt(i), y = b.charAt(j);
            if (Character.isDigit(x) && Character.isDigit(y)) {
                int i2 = i, j2 = j;
                while (i2 < a.length() && Character.isDigit(a.charAt(i2))) i2++;
                while (j2 < b.length() && Character.isDigit(b.charAt(j2))) j2++;
                String p = a.substring(i, i2).replaceFirst("^0+(?=.)", ""), q = b.substring(j, j2).replaceFirst("^0+(?=.)", "");
                int c = p.length() != q.length() ? p.length() - q.length() : p.compareTo(q);
                if (c != 0) return c;
                i = i2; j = j2;
            } else {
                int c = Character.compare(Character.toLowerCase(x), Character.toLowerCase(y));
                if (c != 0) return c;
                i++; j++;
            }
        }
        return (a.length() - i) - (b.length() - j);
    };

    private static void collect(File dir, String rel, List<String> out, int depth) {
        File[] all = dir.listFiles();
        if (all == null || depth > 32) return;
        Arrays.sort(all, (x, y) -> x.isDirectory() != y.isDirectory() ? (x.isDirectory() ? -1 : 1) : NATURAL.compare(x.getName(), y.getName()));
        for (File f : all) {
            String r = rel.isEmpty() ? f.getName() : rel + "/" + f.getName();
            if (f.isDirectory()) collect(f, r, out, depth + 1);
            else if (f.getName().toLowerCase(Locale.ROOT).endsWith(".points2")) out.add(r);
        }
    }

    static List<Group> scan(File root) {
        List<Group> groups = new ArrayList<>();
        File[] all = root.listFiles();
        if (all == null) return groups;
        Arrays.sort(all, (x, y) -> NATURAL.compare(x.getName(), y.getName()));
        Group top = new Group();
        top.rel = "";
        for (File f : all) {
            if (f.isDirectory()) {
                Group g = new Group();
                g.rel = f.getName();
                collect(f, g.rel, g.files, 1);
                if (!g.files.isEmpty()) groups.add(g);
            } else if (f.getName().toLowerCase(Locale.ROOT).endsWith(".points2")) top.files.add(f.getName());
        }
        if (!top.files.isEmpty()) groups.add(top);
        return groups;
    }

    /** The files the stored entries give (fury_models_resolve: a folder at any depth gives
     *  every file under it, a file itself). */
    static Set<String> checkedFiles(List<Group> groups, List<String> entries) {
        Set<String> on = new HashSet<>();
        for (Group g : groups)
            for (String f : g.files)
                for (String e : entries)
                    if (f.equals(e) || f.startsWith(e + "/")) on.add(f);
        return on;
    }

    /** settings_window.cpp tree_selection: a folder whose files are all ticked as itself,
     *  else its ticked files. */
    static List<String> entries(List<Group> groups, Set<String> on) {
        List<String> out = new ArrayList<>();
        for (Group g : groups) {
            int n = 0;
            for (String f : g.files) if (on.contains(f)) n++;
            if (n == 0) continue;
            if (n == g.files.size() && !g.rel.isEmpty()) out.add(g.rel);
            else for (String f : g.files) if (on.contains(f)) out.add(f);
        }
        return out;
    }

    private void buildModels() {
        final int kind = ModelFolder.kind(this);
        File root = ModelFolder.root(this, false);
        final List<Group> groups = scan(root);
        LinearLayout r = row();
        TextView where = label(R.string.sec_models);
        Uri tree = ModelFolder.tree(this);
        where.setText(kind == ModelFolder.ROOT_MIRROR ? getString(R.string.models_from_folder, folderText(tree))
                : kind == ModelFolder.ROOT_LEGACY ? getString(R.string.models_from_legacy, root.getAbsolutePath())
                : getString(R.string.models_from_examples));
        where.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        where.setTextColor(themeColour(android.R.attr.textColorSecondary));
        r.addView(where, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        r.addView(info(R.string.info_models));
        list.addView(r);
        if (groups.isEmpty()) { note(getString(R.string.models_none_found)); return; }
        // As the wallpaper plays it (furia_lwp.cpp model_set): the chosen, else Fury, else
        // every model of the root; the last said in a note. A tick stores the boxes shown.
        Set<String> chosen = checkedFiles(groups, s.models);
        if (chosen.isEmpty()) chosen = checkedFiles(groups, Arrays.asList(Settings.DEFAULT_MODELS));
        if (chosen.isEmpty()) {
            for (Group g : groups) chosen.addAll(g.files);
            note(getString(R.string.models_all_play));
        }
        final Set<String> on = chosen;
        for (final Group g : groups) {
            final LinearLayout head = row();
            final CheckBox folder = new CheckBox(this);
            final TextView folderName = label(R.string.sec_models);
            final LinearLayout files = new LinearLayout(this);
            files.setOrientation(LinearLayout.VERTICAL);
            files.setPadding(dp(32), 0, 0, 0);
            files.setVisibility(View.GONE);
            final List<CheckBox> boxes = new ArrayList<>();
            final boolean[] quiet = { false };   // boxes set by code: no listener runs
            final String name = g.rel.isEmpty() ? getString(R.string.models_root_files) : g.rel;
            folder.setContentDescription(name);
            // The folder's box and count, and the files' boxes, from `on`; then stored.
            final Runnable show = () -> {
                quiet[0] = true;
                int n = 0;
                for (int k = 0; k < g.files.size(); k++) {
                    boolean c = on.contains(g.files.get(k));
                    if (c) n++;
                    boxes.get(k).setChecked(c);
                }
                folder.setChecked(n == g.files.size());
                folderName.setText(n == 0 || n == g.files.size() ? getString(R.string.models_count, name, g.files.size())
                                                                 : getString(R.string.models_count_part, name, n, g.files.size()));
                quiet[0] = false;
            };
            for (final String f : g.files) {
                LinearLayout fr = row();
                CheckBox b = new CheckBox(this);
                String shown = g.rel.isEmpty() ? f : f.substring(g.rel.length() + 1);
                shown = shown.substring(0, shown.length() - ".points2".length());
                b.setContentDescription(shown);
                TextView fl = label(R.string.sec_models);
                fl.setText(shown);
                b.setOnCheckedChangeListener((cb, c) -> {
                    if (quiet[0]) return;
                    if (c) on.add(f); else on.remove(f);
                    show.run();
                    s.models = entries(groups, on);
                    commit();
                });
                boxes.add(b);
                fr.addView(b);
                fr.addView(fl, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                files.addView(fr);
            }
            // A click on the folder's box: all of it ticked, or (all ticked before) none (tree_toggle).
            folder.setOnCheckedChangeListener((cb, c) -> {
                if (quiet[0]) return;
                boolean all = true;
                for (String f : g.files) all &= on.contains(f);
                for (String f : g.files) if (all) on.remove(f); else on.add(f);
                show.run();
                s.models = entries(groups, on);
                commit();
            });
            show.run();
            head.addView(folder);
            head.addView(folderName, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            final ImageButton expand = new ImageButton(this);
            expand.setImageResource(android.R.drawable.arrow_down_float);
            expand.setImageTintList(ColorStateList.valueOf(themeColour(android.R.attr.textColorSecondary)));
            TypedValue tv = new TypedValue();
            getTheme().resolveAttribute(android.R.attr.selectableItemBackgroundBorderless, tv, true);
            expand.setBackgroundResource(tv.resourceId);
            expand.setContentDescription(getString(R.string.models_expand));
            expand.setOnClickListener(v -> {
                boolean open = files.getVisibility() != View.VISIBLE;
                files.setVisibility(open ? View.VISIBLE : View.GONE);
                expand.setImageResource(open ? android.R.drawable.arrow_up_float : android.R.drawable.arrow_down_float);
            });
            folderName.setOnClickListener(v -> expand.performClick());   // the name opens the folder, never ticks it
            head.addView(expand, new LinearLayout.LayoutParams(dp(44), dp(44)));
            list.addView(head);
            list.addView(files);
        }
    }

    // ---- the model folder ---------------------------------------------------------------

    private String folderText(Uri tree) {
        if (tree == null) return getString(R.string.model_folder_none);
        String p = ModelFolder.describe(this, tree);
        return ModelFolder.available(this, tree) ? p : getString(R.string.model_folder_unavailable, p);
    }

    /** "Model folder" and its path; the whole row opens the dialog. */
    private void folderRow() {
        LinearLayout r = row();
        LinearLayout texts = new LinearLayout(this);
        texts.setOrientation(LinearLayout.VERTICAL);
        texts.addView(label(R.string.model_folder));
        TextView path = label(R.string.model_folder);
        path.setText(folderText(ModelFolder.tree(this)));
        path.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        path.setTextColor(themeColour(android.R.attr.textColorSecondary));
        texts.addView(path);
        r.addView(texts, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        r.addView(info(R.string.info_model_folder));
        TypedValue tv = new TypedValue();
        getTheme().resolveAttribute(android.R.attr.selectableItemBackground, tv, true);
        r.setBackgroundResource(tv.resourceId);
        r.setOnClickListener(v -> showFolderDialog());
        list.addView(r);
    }

    /** The text, the picked folder's path, Choose (the system picker; the dialog stays) and
     *  Confirm selection (once a folder is picked). Back cancels: shown again at the next
     *  start of the screen while no folder is stored. */
    private void showFolderDialog() {
        if (folderDialog != null && folderDialog.isShowing()) return;
        if (candidate == null) candidate = ModelFolder.tree(this);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24), dp(16), dp(24), 0);
        TextView text = label(R.string.model_folder_text);
        box.addView(text);
        folderPath = label(R.string.model_folder_none);
        folderPath.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        folderPath.setTextColor(themeColour(android.R.attr.textColorSecondary));
        folderPath.setPadding(0, dp(16), 0, dp(4));
        box.addView(folderPath);
        folderDialog = new AlertDialog.Builder(this).setTitle(R.string.model_folder).setView(box)
                .setNegativeButton(R.string.model_folder_choose, null)
                .setPositiveButton(R.string.model_folder_confirm, null)
                .setOnCancelListener(d -> {
                    if (candidate != null && !candidate.equals(ModelFolder.tree(this))) ModelFolder.release(this, candidate);
                    candidate = null;
                })
                .create();
        folderDialog.setCanceledOnTouchOutside(false);
        folderDialog.show();
        // Set after show: these buttons do not close the dialog.
        folderDialog.getButton(AlertDialog.BUTTON_NEGATIVE).setOnClickListener(v -> chooseFolder());
        folderDialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> confirmFolder());
        showCandidate();
    }

    private void showCandidate() {
        if (folderDialog == null) return;
        folderPath.setText(candidate == null ? getString(R.string.model_folder_none) : ModelFolder.describe(this, candidate));
        folderDialog.getButton(AlertDialog.BUTTON_POSITIVE).setEnabled(candidate != null);
    }

    private void chooseFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        try {
            startActivityForResult(i, REQ_TREE);
        } catch (ActivityNotFoundException | SecurityException e) {
            Toast.makeText(this, R.string.model_folder_no_picker, Toast.LENGTH_LONG).show();
        }
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        super.onActivityResult(req, result, data);
        if (req != REQ_TREE || result != RESULT_OK || data == null || data.getData() == null) return;   // cancelled: as it was
        Uri u = data.getData();
        ModelFolder.keep(this, u, data.getFlags());
        if (candidate != null && !candidate.equals(u) && !candidate.equals(ModelFolder.tree(this))) ModelFolder.release(this, candidate);
        candidate = u;
        if (folderDialog == null || !folderDialog.isShowing()) showFolderDialog();
        showCandidate();
    }

    private void confirmFolder() {
        final Uri u = candidate;
        if (u == null) return;
        Uri old = ModelFolder.tree(this);
        ModelFolder.setTree(this, u);
        if (old != null && !old.equals(u)) ModelFolder.release(this, old);
        folderDialog.dismiss();
        candidate = null;
        rebuild();
        ModelFolder.confirm(this, u, text -> {
            if (!isDestroyed()) Toast.makeText(this, text, Toast.LENGTH_LONG).show();
        }, d -> { if (resumed && !isFinishing() && !isDestroyed()) rebuild(); });
    }

    // ---- the colours --------------------------------------------------------------------

    /** settings_window.cpp swatch_rgb: a linear colour scaled to a full peak, sRGB-encoded. */
    static int swatchRgb(float[] c, int at) {
        float m = Math.max(c[at], Math.max(c[at + 1], c[at + 2]));
        int[] o = new int[3];
        for (int k = 0; k < 3 && m > 0f; k++) {
            double x = c[at + k] / m;
            double e = x <= 0.0031308 ? 12.92 * x : 1.055 * Math.pow(x, 1.0 / 2.4) - 0.055;
            o[k] = Math.max(0, Math.min(255, (int) (e * 255.0 + 0.5)));
        }
        return Color.rgb(o[0], o[1], o[2]);
    }

    /** The two colours mode, hue and custom give (fury_colours_resolve), as swatches. */
    private int[] swatches(int mode, float hue, float[] custom) {
        float[] game = gameColours != null ? gameColours : new float[] { .5f, .5f, .5f, .5f, .5f, .5f };
        float[] c = FuriaWallpaperService.nativeResolveColours(game, mode, hue, custom);
        return new int[] { swatchRgb(c, 0), swatchRgb(c, 3) };
    }

    private View swatch() {
        View v = new View(this);
        GradientDrawable d = new GradientDrawable();
        d.setCornerRadius(dp(4));
        d.setStroke(dp(1), themeColour(android.R.attr.textColorSecondary));
        v.setBackground(d);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(36), dp(24));
        lp.setMargins(dp(6), 0, dp(6), 0);
        v.setLayoutParams(lp);
        return v;
    }

    private static void paint(View v, int rgb) {
        ((GradientDrawable) v.getBackground()).setColor(rgb);
    }

    private void showColours() {
        int[] h = swatches(Settings.COL_HUE, hueBar.getProgress(), s.custom);
        int[] c = swatches(Settings.COL_CUSTOM, s.hue, s.custom);
        for (int i = 0; i < 2; i++) { paint(hueSwatch[i], h[i]); paint(customSwatch[i], c[i]); }
        hueValue.setText(getString(R.string.value_degrees, hueBar.getProgress()));
        for (View v : hueRows) setEnabledAll(v, s.colourMode == Settings.COL_HUE);
        for (View v : customRows) setEnabledAll(v, s.colourMode == Settings.COL_CUSTOM);
    }

    private static void setEnabledAll(View v, boolean on) {
        v.setEnabled(on);
        v.setAlpha(on ? 1f : 0.4f);
        if (v instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) v;
            for (int i = 0; i < g.getChildCount(); i++) g.getChildAt(i).setEnabled(on);
        }
    }

    private void buildColours() {
        radioRow(R.string.colours, R.string.info_colours, new int[] { R.string.col_game, R.string.col_hue, R.string.col_custom },
                s.colourMode, i -> { s.colourMode = i; commit(); showColours(); });
        // Hue shift: 0..360 degrees, as the Windows slider.
        LinearLayout r = row();
        r.addView(label(R.string.hue_shift), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        hueValue = label(R.string.hue_shift);
        r.addView(hueValue);
        for (int i = 0; i < 2; i++) { hueSwatch[i] = swatch(); r.addView(hueSwatch[i]); }
        list.addView(r);
        hueRows.add(r);
        hueBar = new SeekBar(this);
        hueBar.setMax(360);
        double hh = s.hue % 360.0;
        if (hh < 0) hh += 360.0;
        hueBar.setProgress((int) Math.floor(hh + 0.5));
        hueBar.setContentDescription(getString(R.string.hue_shift));
        hueBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int p, boolean user) { showColours(); }
            @Override public void onStartTrackingTouch(SeekBar sb) { }
            @Override public void onStopTrackingTouch(SeekBar sb) { s.hue = sb.getProgress(); commit(); showColours(); }
        });
        list.addView(hueBar);
        hueRows.add(hueBar);
        // Custom: particles, ramp; each a picker of hue and saturation (the brightness the game's).
        for (int i = 0; i < 2; i++) {
            final int which = i;
            LinearLayout c = row();
            c.addView(label(i == 0 ? R.string.col_particles : R.string.col_ramp), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            customSwatch[i] = swatch();
            c.addView(customSwatch[i]);
            Button b = new Button(this);
            b.setText(R.string.col_change);
            b.setOnClickListener(v -> pickColour(which));
            c.addView(b);
            list.addView(c);
            customRows.add(c);
        }
        showColours();
    }

    /** Hue and saturation sliders for custom colour i, with a swatch; OK stores them. */
    private void pickColour(final int i) {
        float h = s.custom[2 * i], sat = s.custom[2 * i + 1];
        if ((h < 0 || sat < 0) && gameColours != null) {   // unset: start from the game colour's own
            float[] hsv = FuriaWallpaperService.nativeHsv(Arrays.copyOfRange(gameColours, 3 * i, 3 * i + 3));
            if (h < 0) h = hsv[0];
            if (sat < 0) sat = hsv[1];
        }
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(16), dp(20), 0);
        final View sw = swatch();
        sw.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(40)));
        box.addView(sw);
        final TextView hl = label(R.string.col_hue_slider), sl = label(R.string.col_sat_slider);
        final SeekBar hb = new SeekBar(this), sb = new SeekBar(this);
        hb.setMax(359);
        sb.setMax(100);
        hb.setProgress(Math.max(0, Math.min(359, Math.round(h < 0 ? 0 : h))));
        sb.setProgress(Math.max(0, Math.min(100, Math.round((sat < 0 ? 1 : sat) * 100))));
        hb.setContentDescription(getString(R.string.col_hue_slider));
        sb.setContentDescription(getString(R.string.col_sat_slider));
        final Runnable show = () -> {
            float[] cu = s.custom.clone();
            cu[2 * i] = hb.getProgress();
            cu[2 * i + 1] = sb.getProgress() / 100f;
            paint(sw, swatches(Settings.COL_CUSTOM, 0f, cu)[i]);
            hl.setText(getString(R.string.col_hue_slider) + ": " + getString(R.string.value_degrees, hb.getProgress()));
            sl.setText(getString(R.string.col_sat_slider) + ": " + getString(R.string.value_percent, sb.getProgress()));
        };
        SeekBar.OnSeekBarChangeListener l = new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar b, int p, boolean user) { show.run(); }
            @Override public void onStartTrackingTouch(SeekBar b) { }
            @Override public void onStopTrackingTouch(SeekBar b) { }
        };
        hb.setOnSeekBarChangeListener(l);
        sb.setOnSeekBarChangeListener(l);
        box.addView(hl);
        box.addView(hb);
        box.addView(sl);
        box.addView(sb);
        show.run();
        new AlertDialog.Builder(this).setTitle(i == 0 ? R.string.col_particles : R.string.col_ramp).setView(box)
                .setPositiveButton(R.string.ok, (d, w) -> {
                    s.custom[2 * i] = hb.getProgress();
                    s.custom[2 * i + 1] = sb.getProgress() / 100f;
                    commit();
                    showColours();
                })
                .setNegativeButton(R.string.cancel, null).show();
    }
}
