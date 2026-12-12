package furia.lwp;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.math.BigDecimal;
import java.math.MathContext;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * The settings: {@code <files dir>/settings.ini}, the Windows build's settings.ini
 * format, sections, keys and value meanings (src/wallpaper_main.cpp load_settings /
 * save_settings, fury_scene.h FuryEffects, fury_logic.h FuryColours), read natively
 * by android/jni/furia_settings.cpp. Keys this screen does not edit (fps, [pause],
 * anything else) are kept as they are. Android only: [android]
 * pause_battery_saver. The table: android/README.md.
 */
final class Settings {
    /** [effects] keys, as FuryEffects::kKeys (fury_scene.cpp) without the glitch ([display]). */
    static final String[] FX_KEYS = { "music", "particle_pulse", "glow_pulse", "wave", "start_pulse", "colour_ramp", "fog", "dof",
            "camera_motion", "paths_static", "paths_morph", "paths_dynamic", "trail", "glow", "band", "scanlines", "bloom",
            "exposure", "start_effect" };
    /** [music] source: wallpaper_main.cpp kMusicMenu, kMusicPc (here the phone's output), kMusicNone. */
    static final int MUSIC_MENU = 0, MUSIC_PC = 1, MUSIC_NONE = 2;
    /** FuryColours::Mode. */
    static final int COL_GAME = 0, COL_HUE = 1, COL_CUSTOM = 2;
    /** Default model set: fury_models_default(). */
    static final String DEFAULT_MODELS = "Fury";

    // section -> key -> value (lower-case names; first occurrence wins, as GetPrivateProfileString)
    private final LinkedHashMap<String, LinkedHashMap<String, String>> ini = new LinkedHashMap<>();

    int res = 720;                       // [display] resolution: 0 (auto), 720, 1080, 1440, 2160
    boolean glitch = true;               // [display] glitch
    final boolean[] fx = new boolean[FX_KEYS.length];   // [effects]
    int music = MUSIC_MENU;              // [music] source: menu, pc (the phone's output), none
    int colourMode = COL_GAME;           // [colours] mode
    float hue = 0f;                      // [colours] hue (degrees)
    final float[] custom = { -1f, -1f, -1f, -1f };   // [colours] particles, ramp: hue, saturation (-1: the game colour's)
    List<String> models = new ArrayList<>();         // [models] count, model1..
    float hold = 0f, morphWait = 0f;     // [models] hold_seconds, morph_wait_seconds
    float pcResponse = 2f;               // [music] pc_response (load_settings: 0.25..8, else 2; the slider 1.0..4.0)
    boolean pauseSaver = false;          // [android] pause_battery_saver (default off)
    int freeAfterMinutes = 30;           // [android] free_after_minutes: 5, 10, 15, 30, 45, 60 (stored; not yet acted on natively)
    static final int[] FREE_AFTER = { 5, 10, 15, 30, 45, 60 };

    Settings() {
        java.util.Arrays.fill(fx, true);
        models.add(DEFAULT_MODELS);
    }

    static int fxIndex(String key) {
        for (int i = 0; i < FX_KEYS.length; i++) if (FX_KEYS[i].equals(key)) return i;
        throw new IllegalArgumentException(key);
    }

    boolean fx(String key) { return fx[fxIndex(key)]; }
    void setFx(String key, boolean on) { fx[fxIndex(key)] = on; }

    /** Default: the game's, as the Windows settings window's show_defaults: every effect on,
     *  the glitch on, the menu theme, Fury, the hold and the morph wait the game's, game
     *  colours (the hue and the custom pair kept for a later choice of their mode). Not
     *  touched, not being the game's behaviour: the resolution (as on Windows), and the
     *  Android-only battery saver pause and app icon. */
    void restoreGame() {
        java.util.Arrays.fill(fx, true);
        glitch = true;
        music = MUSIC_MENU;
        models = new ArrayList<>();
        models.add(DEFAULT_MODELS);
        hold = 0f;
        morphWait = 0f;
        pcResponse = 2f;   // show_defaults: the program's default
        colourMode = COL_GAME;
    }

    // ---- reading ------------------------------------------------------------------

    static Settings load(File f) {
        Settings s = new Settings();
        if (!f.exists()) return s;
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            String sec = "";
            for (String line; (line = r.readLine()) != null; ) {
                String t = line.trim();
                if (t.isEmpty() || t.charAt(0) == ';') continue;
                if (t.charAt(0) == '[') {
                    int e = t.indexOf(']');
                    sec = (e < 0 ? t.substring(1) : t.substring(1, e)).trim().toLowerCase(Locale.ROOT);
                    s.section(sec);
                    continue;
                }
                int eq = t.indexOf('=');
                if (eq < 0) continue;
                LinkedHashMap<String, String> keys = s.section(sec);
                String k = t.substring(0, eq).trim().toLowerCase(Locale.ROOT);
                if (!keys.containsKey(k)) keys.put(k, t.substring(eq + 1).trim());
            }
        } catch (IOException e) {
            return new Settings();
        }
        s.parse();
        return s;
    }

    private LinkedHashMap<String, String> section(String name) {
        LinkedHashMap<String, String> m = ini.get(name);
        if (m == null) { m = new LinkedHashMap<>(); ini.put(name, m); }
        return m;
    }

    private String get(String sec, String key) {
        Map<String, String> m = ini.get(sec);
        return m == null ? null : m.get(key);
    }

    private static int leadingInt(String v, int def) {   // GetPrivateProfileInt
        if (v == null || v.isEmpty()) return def;
        int i = 0, sign = 1;
        if (v.charAt(0) == '-' || v.charAt(0) == '+') { sign = v.charAt(0) == '-' ? -1 : 1; i = 1; }
        long n = 0;
        boolean any = false;
        for (; i < v.length() && Character.isDigit(v.charAt(i)) && n < 1000000000L; i++) { n = n * 10 + (v.charAt(i) - '0'); any = true; }
        return any ? (int) (sign * n) : 0;
    }

    private static float leadingFloat(String v, float def) {   // atof
        if (v == null) return def;
        int end = 0;
        while (end < v.length() && "+-0123456789.eE".indexOf(v.charAt(end)) >= 0) end++;
        for (; end > 0; end--) {
            try { return Float.parseFloat(v.substring(0, end)); } catch (NumberFormatException e) { /* shorter */ }
        }
        return 0f;
    }

    private void parse() {
        String rv = get("display", "resolution");
        if (rv != null) {
            String rl = rv.trim().toLowerCase(Locale.ROOT);
            if ("auto".equals(rl) || "native".equals(rl) || "0".equals(rl)) res = 0;
            else if ("4k".equals(rl)) res = 2160;
            else {
                int n = leadingInt(rl, 720);
                if (n <= 0) res = 0;
                else if (n <= 720) res = 720;
                else if (n <= 1080) res = 1080;
                else if (n <= 1440) res = 1440;
                else res = 2160;
            }
        }
        glitch = leadingInt(get("display", "glitch"), 1) != 0;
        for (int i = 0; i < FX_KEYS.length; i++) fx[i] = leadingInt(get("effects", FX_KEYS[i]), 1) != 0;
        String src = get("music", "source");
        // load_settings: menu, pc, none; else the old key pc=1; else no choice (the menu theme).
        music = "menu".equals(src) ? MUSIC_MENU : "pc".equals(src) ? MUSIC_PC : "none".equals(src) ? MUSIC_NONE
                : leadingInt(get("music", "pc"), 0) != 0 ? MUSIC_PC : MUSIC_MENU;
        String m = get("colours", "mode");
        if ("game".equals(m)) colourMode = COL_GAME;
        else if ("hue".equals(m)) colourMode = COL_HUE;
        else if ("custom".equals(m)) colourMode = COL_CUSTOM;
        String h = get("colours", "hue");
        if (h != null) {
            try { float x = Float.parseFloat(h.split(" ")[0]); if (!Float.isNaN(x) && !Float.isInfinite(x)) hue = x; } catch (NumberFormatException e) { /* kept */ }
        }
        for (int i = 0; i < 2; i++) {   // FuryColours::set_ini: "<hue> <saturation>"
            String v = get("colours", i == 0 ? "particles" : "ramp");
            if (v == null) continue;
            String[] p = v.trim().split("\\s+");
            if (p.length < 2) continue;
            try {
                float a = Float.parseFloat(p[0]), b = Float.parseFloat(p[1]);
                custom[2 * i] = a < 0 ? -1f : a;
                custom[2 * i + 1] = b < 0 ? -1f : Math.min(b, 1f);
            } catch (NumberFormatException e) { /* kept */ }
        }
        int n = leadingInt(get("models", "count"), -1);   // load_models_ini
        if (n >= 0) {
            models = new ArrayList<>();
            for (int i = 1; i <= n && i <= 100000; i++) {
                String e = norm(decode(get("models", "model" + i)));
                if (!e.isEmpty()) models.add(e);
            }
        }
        hold = seconds(get("models", "hold_seconds"));
        morphWait = seconds(get("models", "morph_wait_seconds"));
        float pr = leadingFloat(get("music", "pc_response"), 2f);   // load_settings: wcstof, 0.25..8 else 2
        pcResponse = pr >= 0.25f && pr <= 8f ? pr : 2f;
        pauseSaver = leadingInt(get("android", "pause_battery_saver"), 0) != 0;
        int fm = leadingInt(get("android", "free_after_minutes"), 30);
        freeAfterMinutes = fm == 5 || fm == 10 || fm == 15 || fm == 45 || fm == 60 ? fm : 30;
    }

    private static float seconds(String v) {
        float x = leadingFloat(v, 0f);
        return x > 0f && x <= 86400f ? x : 0f;
    }

    /** fury_models_norm: '\' to '/', no leading or trailing '/'. */
    static String norm(String e) {
        if (e == null) return "";
        String s = e.replace('\\', '/');
        int a = 0, b = s.length();
        while (a < b && s.charAt(a) == '/') a++;
        while (b > a && s.charAt(b - 1) == '/') b--;
        return s.substring(a, b);
    }

    /** wallpaper_main.cpp ini_decode: %XX bytes of UTF-8. */
    static String decode(String w) {
        if (w == null) return "";
        ByteArrayOutputStream u = new ByteArrayOutputStream();
        byte[] b = w.getBytes(StandardCharsets.UTF_8);
        for (int i = 0; i < b.length; i++) {
            if (b[i] == '%' && i + 2 < b.length && hex(b[i + 1]) >= 0 && hex(b[i + 2]) >= 0) {
                u.write(hex(b[i + 1]) * 16 + hex(b[i + 2]));
                i += 2;
            } else u.write(b[i]);
        }
        return new String(u.toByteArray(), StandardCharsets.UTF_8);
    }

    private static int hex(byte c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    /** wallpaper_main.cpp ini_encode: bytes outside printable ASCII, and '%', as %XX (UTF-8). */
    static String encode(String w) {
        StringBuilder o = new StringBuilder();
        for (byte x : w.getBytes(StandardCharsets.UTF_8)) {
            int c = x & 0xFF;
            if (c >= 0x20 && c < 0x7F && c != '%') o.append((char) c);
            else o.append(String.format(Locale.ROOT, "%%%02X", c));
        }
        return o.toString();
    }

    /** As C's %g for the values written here (whole numbers, 6 significant digits). */
    static String num(float v) {
        if (v == Math.rint(v) && Math.abs(v) < 1e6f) return Long.toString((long) v);
        return new BigDecimal(Float.toString(v)).round(new MathContext(6)).stripTrailingZeros().toPlainString();
    }

    // ---- writing --------------------------------------------------------------------

    /** Writes every key (save_settings' set, plus the Android one), others kept; atomic (a
     *  new file renamed over the old). */
    boolean save(File f) {
        LinkedHashMap<String, String> d = section("display");
        if (!d.containsKey("fps")) d.put("fps", "60");
        d.put("resolution", res <= 0 ? "auto" : Integer.toString(res));
        d.put("glitch", glitch ? "1" : "0");
        LinkedHashMap<String, String> m = section("music");
        m.put("source", music == MUSIC_PC ? "pc" : music == MUSIC_NONE ? "none" : "menu");
        m.remove("pc");   // the old key, as save_settings
        m.put("pc_response", num(pcResponse));   // save_settings: %g
        LinkedHashMap<String, String> e = section("effects");
        for (int i = 0; i < FX_KEYS.length; i++) e.put(FX_KEYS[i], fx[i] ? "1" : "0");
        LinkedHashMap<String, String> c = section("colours");   // every key, whatever the mode (save_settings)
        c.put("mode", colourMode == COL_HUE ? "hue" : colourMode == COL_CUSTOM ? "custom" : "game");
        c.put("hue", num(hue));
        c.put("particles", num(custom[0]) + " " + num(custom[1]));
        c.put("ramp", num(custom[2]) + " " + num(custom[3]));
        LinkedHashMap<String, String> md = section("models");   // the section anew (save_models_ini)
        md.clear();
        md.put("count", Integer.toString(models.size()));
        for (int i = 0; i < models.size(); i++) md.put("model" + (i + 1), encode(models.get(i)));
        md.put("hold_seconds", num(hold));
        md.put("morph_wait_seconds", num(morphWait));
        section("android").put("pause_battery_saver", pauseSaver ? "1" : "0");
        section("android").put("free_after_minutes", Integer.toString(freeAfterMinutes));
        File tmp = new File(f.getPath() + ".new");
        try (Writer w = new OutputStreamWriter(new FileOutputStream(tmp), StandardCharsets.UTF_8)) {
            for (Map.Entry<String, LinkedHashMap<String, String>> s : ini.entrySet()) {
                if (s.getKey().isEmpty() && s.getValue().isEmpty()) continue;
                w.write("[" + s.getKey() + "]\r\n");   // CRLF, as WritePrivateProfileString
                for (Map.Entry<String, String> k : s.getValue().entrySet()) w.write(k.getKey() + "=" + k.getValue() + "\r\n");
            }
        } catch (IOException x) {
            tmp.delete();
            return false;
        }
        return tmp.renameTo(f);
    }
}
