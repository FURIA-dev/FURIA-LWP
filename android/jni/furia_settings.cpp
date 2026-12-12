// The settings file (furia_settings.h) and the settings screen's two native helpers
// (the colour swatches: the game's colours and fury_colours_resolve, the code the
// wallpaper itself uses, so a swatch shows what will be drawn).
#include "furia_settings.h"

#include "fury_models.h"

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <jni.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace {

std::string trim(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

std::string lower(std::string s)
{
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// [section] -> key -> value, as GetPrivateProfileString reads them: names without
// case, spaces around trimmed, ';' comments, the first of a key in its section wins.
using Ini = std::map<std::string, std::map<std::string, std::string>>;

bool read_ini(const std::string& path, Ini& ini)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string sec;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        const std::string s = trim(line);
        if (s.empty() || s[0] == ';') continue;
        if (s[0] == '[') {
            const size_t e = s.find(']');
            sec = lower(trim(s.substr(1, e == std::string::npos ? std::string::npos : e - 1)));
            continue;
        }
        const size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        auto& keys = ini[sec];
        const std::string k = lower(trim(s.substr(0, eq)));
        if (!keys.count(k)) keys[k] = trim(s.substr(eq + 1));
    }
    fclose(f);
    return true;
}

const std::string* get(const Ini& ini, const char* sec, const char* key)
{
    auto s = ini.find(sec);
    if (s == ini.end()) return nullptr;
    auto k = s->second.find(key);
    return k == s->second.end() ? nullptr : &k->second;
}

int get_int(const Ini& ini, const char* sec, const char* key, int def)   // GetPrivateProfileInt: the leading integer
{
    const std::string* v = get(ini, sec, key);
    return v && !v->empty() ? atoi(v->c_str()) : def;
}

// As wallpaper_main.cpp ini_decode: %XX bytes (UTF-8), other bytes as they are.
std::wstring ini_decode(const std::string& w)
{
    std::string u;
    for (size_t i = 0; i < w.size(); i++) {
        if (w[i] == '%' && i + 2 < w.size() && isxdigit((unsigned char)w[i + 1]) && isxdigit((unsigned char)w[i + 2])) {
            u += (char)strtol(w.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else u += w[i];
    }
    return fury_wide(u);
}

// As wallpaper_main.cpp's seconds keys: 0 < v <= 1 day, else 0 (the game's).
float seconds(const Ini& ini, const char* key)
{
    const std::string* v = get(ini, "models", key);
    const float x = v ? (float)atof(v->c_str()) : 0.0f;
    return x > 0.0f && x <= 86400.0f ? x : 0.0f;
}

}   // namespace

bool android_settings_load(const std::string& path, AndroidSettings& s)
{
    s = AndroidSettings();
    Ini ini;
    if (!read_ini(path, ini)) return false;
    // [display] resolution, [display] glitch: load_settings'.
    if (const std::string* rv = get(ini, "display", "resolution")) {
        const std::string rl = lower(trim(*rv));
        if (rl == "auto" || rl == "native" || rl == "0") s.res = 0;
        else if (rl == "4k") s.res = 2160;
        else {
            const int n = atoi(rl.c_str());
            if (n <= 0) s.res = 0;
            else if (n <= 720) s.res = 720;
            else if (n <= 1080) s.res = 1080;
            else if (n <= 1440) s.res = 1440;
            else s.res = 2160;
        }
    }
    // [effects], [display] glitch, [colours]: the shared reader (fury_scene.cpp).
    s.fx.load_ini(path);
    s.glitch = s.fx.glitch;
    // [music] source: menu, pc (here the phone's output), none; load_settings' old
    // key [music] pc=1 when source says nothing it knows. pc_response as there.
    const std::string* v = get(ini, "music", "source");
    s.music = v && *v == "menu" ? kAndroidMusicMenu : v && *v == "pc" ? kAndroidMusicPc : v && *v == "none" ? kAndroidMusicNone
            : get_int(ini, "music", "pc", 0) != 0 ? kAndroidMusicPc : -1;
    if (const std::string* r = get(ini, "music", "pc_response")) {
        const float e = strtof(r->c_str(), nullptr);
        s.pc_response = e >= 0.25f && e <= 8.0f ? e : 2.0f;
    }
    // [models]: load_models_ini's. No count: the default (Fury); count=0 or entries
    // that name nothing: an empty selection, which plays the default (model_set).
    const int n = get_int(ini, "models", "count", -1);
    if (n >= 0) {
        s.models.clear();
        for (int i = 1; i <= n && i <= 100000; i++) {
            const std::string* e = get(ini, "models", ("model" + std::to_string(i)).c_str());
            if (!e) continue;
            const std::wstring m = fury_models_norm(ini_decode(*e));
            if (!m.empty()) s.models.push_back(m);
        }
    }
    s.hold = seconds(ini, "hold_seconds");
    s.morph_wait = seconds(ini, "morph_wait_seconds");
    s.pause_battery_saver = get_int(ini, "android", "pause_battery_saver", 0) != 0;
    const int fm = get_int(ini, "android", "free_after_minutes", 30);
    s.free_after_minutes = fm == 5 || fm == 10 || fm == 15 || fm == 45 || fm == 60 ? fm : 30;
    return true;
}

std::string AndroidSettings::line() const
{
    std::string off;
    for (int i = 0; FuryEffects::kKeys[i]; i++)
        if (strcmp(FuryEffects::kKeys[i], "glitch") && !fx.get(FuryEffects::kKeys[i])) off += std::string(off.empty() ? "" : ",") + FuryEffects::kKeys[i];
    std::string m;
    for (const std::wstring& e : models) m += (m.empty() ? "" : ",") + fury_utf8(e);
    char b[512];
    char rbuf[16];
    if (res <= 0) snprintf(rbuf, sizeof rbuf, "auto");
    else snprintf(rbuf, sizeof rbuf, "%d", res);
    snprintf(b, sizeof b, "resolution %s, glitch %d, music %s, hold %g s, morph wait %g s, colours %s, pause in battery saver %d, free memory after %d min off", rbuf,
             (int)glitch, music == kAndroidMusicMenu ? "menu" : music == kAndroidMusicPc ? "this phone's output" : music == kAndroidMusicNone ? "none" : "(default)", (double)hold,
             (double)morph_wait, fx.colours.spec().c_str(), (int)pause_battery_saver, free_after_minutes);
    return std::string(b) + ", effects off [" + off + "], models [" + m + "]";
}

// ---- the settings screen's helpers (static natives of FuriaWallpaperService) ----

extern "C" {

// The envsettings' Particle Colour and Ramp Colour (linear RGB, 6 floats), from the
// APK's assets/data/fury.env through FuryEnv::load (a copy in `cache`); null if
// it cannot be read.
JNIEXPORT jfloatArray JNICALL Java_furia_lwp_FuriaWallpaperService_nativeGameColours(JNIEnv* env, jclass, jobject assets, jstring cache)
{
    AAssetManager* am = AAssetManager_fromJava(env, assets);
    const char* c = env->GetStringUTFChars(cache, nullptr);
    const std::string path = std::string(c) + "/fury.env";
    env->ReleaseStringUTFChars(cache, c);
    AAsset* a = am ? AAssetManager_open(am, "data/fury.env", AASSET_MODE_BUFFER) : nullptr;
    if (!a) return nullptr;
    bool ok = false;
    if (FILE* f = fopen(path.c_str(), "wb")) {
        const size_t n = (size_t)AAsset_getLength(a);
        ok = fwrite(AAsset_getBuffer(a), 1, n, f) == n;
        ok = fclose(f) == 0 && ok;
    }
    AAsset_close(a);
    FuryEnv e;
    std::string err;
    ok = ok && e.load(path, err);
    remove(path.c_str());
    if (!ok) return nullptr;
    float v[6];
    memcpy(v, e.particle_colour, sizeof e.particle_colour);
    memcpy(v + 3, e.ramp_colour, sizeof e.ramp_colour);
    jfloatArray out = env->NewFloatArray(6);
    env->SetFloatArrayRegion(out, 0, 6, v);
    return out;
}

// fury_colours_resolve: the particles' and the ramp's colours (6 floats, linear)
// for mode (FuryColours::Mode), hue (degrees), custom {h, s, h, s} (-1: the game's),
// from the game's two (6 floats).
JNIEXPORT jfloatArray JNICALL Java_furia_lwp_FuriaWallpaperService_nativeResolveColours(JNIEnv* env, jclass, jfloatArray game, jint mode,
                                                                                         jfloat hue, jfloatArray custom)
{
    float g[6] = {}, cu[4] = { -1, -1, -1, -1 };
    env->GetFloatArrayRegion(game, 0, 6, g);
    env->GetFloatArrayRegion(custom, 0, 4, cu);
    FuryColours c;
    c.mode = mode;
    c.hue = hue;
    c.h[0] = cu[0]; c.s[0] = cu[1]; c.h[1] = cu[2]; c.s[1] = cu[3];
    float o[6];
    fury_colours_resolve(c, g, g + 3, o, o + 3);
    jfloatArray out = env->NewFloatArray(6);
    env->SetFloatArrayRegion(out, 0, 6, o);
    return out;
}

// fury_rgb_hsv of a linear colour: {h, s, v}.
JNIEXPORT jfloatArray JNICALL Java_furia_lwp_FuriaWallpaperService_nativeHsv(JNIEnv* env, jclass, jfloatArray rgb)
{
    float c[3] = {};
    env->GetFloatArrayRegion(rgb, 0, 3, c);
    double h, s, v;
    fury_rgb_hsv(c, h, s, v);
    const float o[3] = { (float)h, (float)s, (float)v };
    jfloatArray out = env->NewFloatArray(3);
    env->SetFloatArrayRegion(out, 0, 3, o);
    return out;
}

}   // extern "C"
