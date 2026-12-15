#include "furia_settings.h"

#include "fury_models.h"

#include <mach-o/dyld.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {

std::string resource_dir;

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

bool dir_exists(const std::string& p)
{
    struct stat st{};
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool file_exists(const std::string& p)
{
    struct stat st{};
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

void mkdir_p(const std::string& path)
{
    if (path.empty() || dir_exists(path)) return;
    const size_t sl = path.find_last_of('/');
    if (sl != std::string::npos && sl > 0) mkdir_p(path.substr(0, sl));
    mkdir(path.c_str(), 0755);
}

std::string dir_of(const std::string& p)
{
    const size_t sl = p.find_last_of('/');
    return sl == std::string::npos ? "." : sl == 0 ? "/" : p.substr(0, sl);
}

std::string real_path_or(const std::string& p)
{
    char buf[PATH_MAX];
    return realpath(p.c_str(), buf) ? std::string(buf) : p;
}

bool copy_file(const std::string& src, const std::string& dst)
{
    FILE* in = fopen(src.c_str(), "rb");
    if (!in) return false;
    const std::string tmp = dst + ".part";
    FILE* out = fopen(tmp.c_str(), "wb");
    if (!out) { fclose(in); return false; }
    char buf[1 << 15];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    ok = !ferror(in) && ok;
    fclose(in);
    ok = fclose(out) == 0 && ok;
    if (ok) ok = rename(tmp.c_str(), dst.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    return ok;
}

// Same INI encoding as Windows (wallpaper_main.cpp ini_encode / ini_decode).
std::string ini_encode(const std::wstring& w)
{
    const std::string u = fury_utf8(w);
    std::string o;
    for (unsigned char c : u) {
        if (c >= 0x20 && c < 0x7F && c != '%') o += (char)c;
        else { char b[4]; snprintf(b, sizeof b, "%%%02X", c); o += b; }
    }
    return o;
}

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

using IniMap = std::map<std::string, std::map<std::string, std::string>>;

// Ordered INI representation so saving keeps unknown sections/keys cleanly.
struct OrderedIni {
    struct Entry { std::string key_lc, key, val; };
    struct Section { std::string name_lc, name; std::vector<Entry> entries; };
    std::vector<Section> secs;

    Section& section(const std::string& name)
    {
        const std::string lc = lower(name);
        for (Section& s : secs) if (s.name_lc == lc) return s;
        secs.push_back({ lc, name, {} });
        return secs.back();
    }

    void clear_section(const std::string& name)
    {
        const std::string lc = lower(name);
        for (Section& s : secs) if (s.name_lc == lc) { s.entries.clear(); return; }
    }

    void set(const std::string& sec, const std::string& key, const std::string& val)
    {
        Section& s = section(sec);
        const std::string klc = lower(key);
        for (Entry& e : s.entries) if (e.key_lc == klc) { e.val = val; return; }
        s.entries.push_back({ klc, key, val });
    }

    void erase(const std::string& sec, const std::string& key)
    {
        const std::string slc = lower(sec), klc = lower(key);
        for (Section& s : secs) {
            if (s.name_lc != slc) continue;
            for (auto it = s.entries.begin(); it != s.entries.end(); ++it)
                if (it->key_lc == klc) { s.entries.erase(it); return; }
        }
    }

    bool load(const std::string& path)
    {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        std::string cur;
        char line[4096];
        while (fgets(line, sizeof line, f)) {
            const std::string s = trim(line);
            if (s.empty() || s[0] == ';') continue;
            if (s[0] == '[') {
                const size_t e = s.find(']');
                cur = trim(s.substr(1, e == std::string::npos ? std::string::npos : e - 1));
                section(cur);
                continue;
            }
            const size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = trim(s.substr(0, eq));
            const std::string v = trim(s.substr(eq + 1));
            Section& sc = section(cur);
            const std::string klc = lower(k);
            bool found = false;
            for (const Entry& e : sc.entries) if (e.key_lc == klc) { found = true; break; }
            if (!found) sc.entries.push_back({ klc, k, v });
        }
        fclose(f);
        return true;
    }

    bool save(const std::string& path) const
    {
        mkdir_p(dir_of(path));
        const std::string tmp = path + ".new";
        FILE* f = fopen(tmp.c_str(), "wb");
        if (!f) return false;
        bool ok = true;
        bool first = true;
        for (const Section& s : secs) {
            if (s.entries.empty()) continue;
            if (!first) ok = fputs("\r\n", f) >= 0 && ok;
            first = false;
            if (!s.name.empty()) ok = fprintf(f, "[%s]\r\n", s.name.c_str()) > 0 && ok;
            for (const Entry& e : s.entries)
                ok = fprintf(f, "%s=%s\r\n", e.key.c_str(), e.val.c_str()) > 0 && ok;
        }
        ok = fflush(f) == 0 && ok;
        ok = fsync(fileno(f)) == 0 && ok;
        ok = fclose(f) == 0 && ok;
        if (ok) ok = rename(tmp.c_str(), path.c_str()) == 0;
        if (!ok) unlink(tmp.c_str());
        return ok;
    }
};

bool read_ini(const std::string& path, IniMap& ini)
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

const std::string* get_val(const IniMap& ini, const char* sec, const char* key)
{
    auto s = ini.find(sec);
    if (s == ini.end()) return nullptr;
    auto k = s->second.find(key);
    return k == s->second.end() ? nullptr : &k->second;
}

int get_int(const IniMap& ini, const char* sec, const char* key, int def)
{
    const std::string* v = get_val(ini, sec, key);
    return v && !v->empty() ? atoi(v->c_str()) : def;
}

int parse_resolution_val(const IniMap& ini, int def)
{
    const std::string* v = get_val(ini, "display", "resolution");
    if (!v || v->empty()) return def;
    const std::string lc = lower(*v);
    if (lc == "auto" || lc == "native" || lc == "0") return 0;
    if (lc == "4k") return 2160;
    if (lc == "5k") return 2880;
    const int n = atoi(lc.c_str());
    if (n <= 0) return 0;
    if (n <= 720) return 720;
    if (n >= 2880) return 2880;
    if (n < 1080) return 1080;
    return n;
}

float get_seconds(const IniMap& ini, const char* key)
{
    const std::string* v = get_val(ini, "models", key);
    const float x = v ? (float)atof(v->c_str()) : 0.0f;
    return x > 0.0f && x <= 86400.0f ? x : 0.0f;
}

std::string xml_escape(const std::string& s)
{
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '"') o += "&quot;";
        else o += c;
    }
    return o;
}

std::string launch_agent_path()
{
    if (const char* e = getenv("FURY_LAUNCH_AGENT")) if (*e) return e;
    const char* home = getenv("HOME");
    if (!home || !*home) return {};
    return std::string(home) + "/Library/LaunchAgents/dev.furia.lwp.plist";
}

bool has_any_points2(const std::string& root)
{
    const std::vector<FuryModelNode> nodes = fury_models_scan(fury_wide(root));
    for (const FuryModelNode& n : nodes) if (!n.folder) return true;
    return false;
}

void seed_examples_if_empty(const std::string& models_root)
{
    if (has_any_points2(models_root)) return;
    const std::string ex = macos_examples_dir();
    if (ex.empty() || !dir_exists(ex)) return;
    const std::string dst_dir = models_root + "/Examples";
    mkdir_p(dst_dir);
    DIR* d = opendir(ex.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        const std::string name = e->d_name;
        if (name.size() <= 8) continue;
        if (lower(name.substr(name.size() - 8)) != ".points2") continue;
        copy_file(ex + "/" + name, dst_dir + "/" + name);
    }
    closedir(d);
}

}   // namespace

bool macos_settings_load(const std::string& path, MacSettings& s)
{
    s = MacSettings();
    IniMap ini;
    if (!read_ini(path, ini)) return false;
    s.fps = 60;
    s.res = parse_resolution_val(ini, 0);
    s.fx.load_ini(path);
    s.glitch = s.fx.glitch;
    s.pause_fullscreen = get_int(ini, "pause", "fullscreen", 1) != 0;
    s.pause_covered = get_int(ini, "pause", "covered", 1) != 0;
    const std::string* v = get_val(ini, "music", "source");
    s.music = v && *v == "menu" ? kMacMusicMenu : v && *v == "pc" ? kMacMusicPc : v && *v == "none" ? kMacMusicNone
            : get_int(ini, "music", "pc", 0) != 0 ? kMacMusicPc : -1;
    if (const std::string* r = get_val(ini, "music", "pc_response")) {
        const float e = strtof(r->c_str(), nullptr);
        s.pc_response = e >= 0.25f && e <= 8.0f ? e : 2.0f;
    }
    const int n = get_int(ini, "models", "count", -1);
    if (n >= 0) {
        s.models.clear();
        for (int i = 1; i <= n && i <= 100000; i++) {
            const std::string* e = get_val(ini, "models", ("model" + std::to_string(i)).c_str());
            if (!e) continue;
            const std::wstring m = fury_models_norm(ini_decode(*e));
            if (!m.empty()) s.models.push_back(m);
        }
    }
    s.hold = get_seconds(ini, "hold_seconds");
    s.morph_wait = get_seconds(ini, "morph_wait_seconds");
    s.all_displays = get_int(ini, "macos", "all_displays", 1) != 0;
    s.pause_low_power = get_int(ini, "macos", "pause_low_power", 1) != 0;
    s.pause_on_battery = get_int(ini, "macos", "pause_on_battery", 0) != 0;
    return true;
}

bool macos_settings_save(const std::string& path, const MacSettings& s)
{
    OrderedIni ini;
    ini.load(path);   // keep unknown sections/keys (e.g. [android])
    ini.set("display", "fps", "60");
    ini.set("display", "resolution", s.res <= 0 ? "auto" : std::to_string(s.res));
    ini.set("display", "glitch", s.glitch ? "1" : "0");
    ini.set("pause", "fullscreen", s.pause_fullscreen ? "1" : "0");
    ini.set("pause", "covered", s.pause_covered ? "1" : "0");
    ini.set("music", "source", s.music == kMacMusicMenu ? "menu" : s.music == kMacMusicPc ? "pc" : "none");
    ini.erase("music", "pc");
    char buf[32];
    snprintf(buf, sizeof buf, "%g", (double)s.pc_response);
    ini.set("music", "pc_response", buf);
    for (int i = 0; FuryEffects::kKeys[i]; i++) {
        const std::string k = FuryEffects::kKeys[i];
        if (k == "glitch") continue;
        ini.set("effects", k, s.fx.get(k) ? "1" : "0");
    }
    for (int i = 0; FuryColours::kIniKeys[i]; i++) {
        const std::string k = FuryColours::kIniKeys[i];
        ini.set("colours", k, s.fx.colours.ini_value(k));
    }
    ini.clear_section("models");
    ini.set("models", "count", std::to_string(s.models.size()));
    for (size_t i = 0; i < s.models.size(); i++)
        ini.set("models", "model" + std::to_string(i + 1), ini_encode(s.models[i]));
    snprintf(buf, sizeof buf, "%g", (double)s.hold);
    ini.set("models", "hold_seconds", buf);
    snprintf(buf, sizeof buf, "%g", (double)s.morph_wait);
    ini.set("models", "morph_wait_seconds", buf);
    ini.set("macos", "all_displays", s.all_displays ? "1" : "0");
    ini.set("macos", "pause_low_power", s.pause_low_power ? "1" : "0");
    ini.set("macos", "pause_on_battery", s.pause_on_battery ? "1" : "0");
    return ini.save(path);
}

MacPerfPreset macos_detect_perf_preset(const MacSettings& s)
{
    const FuryEffects& f = s.fx;
    if (s.glitch && f.trail && f.glow && f.band && f.scanlines && f.bloom && f.exposure && f.start_effect)
        return kMacPerfFull;
    if ((s.res == 720 || s.res == 1080) && s.glitch && f.trail && f.glow && !f.band && f.scanlines && !f.bloom)
        return kMacPerfBalanced;
    if (s.res == 720 && !s.glitch && f.trail && !f.glow && !f.band && !f.scanlines && !f.bloom)
        return kMacPerfMinimal;
    return kMacPerfCustom;
}

void macos_apply_perf_preset(MacSettings& s, MacPerfPreset preset)
{
    if (preset == kMacPerfFull) {
        s.glitch = true;
        s.fx.glitch = true;
        s.fx.trail = true;
        s.fx.glow = true;
        s.fx.band = true;
        s.fx.scanlines = true;
        s.fx.bloom = true;
        s.fx.exposure = true;
        s.fx.start_effect = true;
    } else if (preset == kMacPerfBalanced) {
        s.res = 1080;
        s.glitch = true;
        s.fx.glitch = true;
        s.fx.trail = true;
        s.fx.glow = true;
        s.fx.band = false;
        s.fx.scanlines = true;
        s.fx.bloom = false;
        s.fx.exposure = true;
    } else if (preset == kMacPerfMinimal) {
        s.res = 720;
        s.glitch = false;
        s.fx.glitch = false;
        s.fx.trail = true;
        s.fx.glow = false;
        s.fx.band = false;
        s.fx.scanlines = false;
        s.fx.bloom = false;
        s.fx.exposure = true;
        s.fx.start_effect = false;
    }
}

std::string MacSettings::summary() const
{
    std::string off;
    for (int i = 0; FuryEffects::kKeys[i]; i++)
        if (strcmp(FuryEffects::kKeys[i], "glitch") && !fx.get(FuryEffects::kKeys[i]))
            off += std::string(off.empty() ? "" : ",") + FuryEffects::kKeys[i];
    std::string m;
    for (const std::wstring& e : models) m += (m.empty() ? "" : ",") + fury_utf8(e);
    char b[512];
    char rbuf[32];
    if (res <= 0) snprintf(rbuf, sizeof rbuf, "auto");
    else snprintf(rbuf, sizeof rbuf, "%dp", res);
    snprintf(b, sizeof b,
             "res=%s glitch=%d music=%s resp=%g hold=%gs morph_wait=%gs colours=%s pause_fs=%d pause_cov=%d all_displays=%d",
             rbuf, (int)glitch,
             music == kMacMusicMenu ? "menu" : music == kMacMusicPc ? "mac" : music == kMacMusicNone ? "none" : "default",
             (double)pc_response, (double)hold, (double)morph_wait, fx.colours.spec().c_str(),
             (int)pause_fullscreen, (int)pause_covered, (int)all_displays);
    return std::string(b) + " off=[" + off + "] models=[" + m + "]";
}

std::string macos_exe_path()
{
    uint32_t sz = 0;
    _NSGetExecutablePath(nullptr, &sz);
    std::string buf(sz, '\0');
    if (_NSGetExecutablePath(&buf[0], &sz) != 0) return {};
    buf.resize(strlen(buf.c_str()));
    return real_path_or(buf);
}

void macos_set_resource_dir(const std::string& directory)
{
    // All ScreenSaverView creation is on AppKit's main thread. Set once before
    // the first renderer starts; subsequent views must not race its readers.
    if (resource_dir.empty()) resource_dir = directory;
}

bool macos_is_screensaver_host() { return !resource_dir.empty(); }

std::string macos_app_support_dir()
{
    const char* home = getenv("HOME");
    std::string dir = (home && *home ? std::string(home) : std::string("/tmp")) + "/Library/Application Support/FURIA-LWP";
    mkdir_p(dir);
    return dir;
}

std::string macos_settings_path()
{
    if (const char* e = getenv("FURY_SETTINGS_INI")) if (*e) return e;
    return macos_app_support_dir() + "/settings.ini";
}

static bool has_data_files(const std::string& d)
{
    return file_exists(d + "/720.rec") && file_exists(d + "/fury.env");
}

std::string macos_data_dir()
{
    if (const char* e = getenv("FURY_DATA_DIR")) if (*e && has_data_files(e)) return e;
    if (!resource_dir.empty() && has_data_files(resource_dir + "/data")) return resource_dir + "/data";
    const std::string exe_dir = dir_of(macos_exe_path());
    const std::string cand[] = {
        exe_dir + "/../Resources/data",
        exe_dir + "/data",
        exe_dir + "/../data",
        exe_dir + "/../../data",
        exe_dir + "/../../../data",
        "data",
    };
    for (const std::string& c : cand)
        if (has_data_files(c)) return real_path_or(c);
    return {};
}

std::string macos_examples_dir()
{
    if (!resource_dir.empty() && has_any_points2(resource_dir + "/examples")) return resource_dir + "/examples";
    const std::string exe_dir = dir_of(macos_exe_path());
    const std::string cand[] = {
        exe_dir + "/../Resources/examples",
        exe_dir + "/examples",
        exe_dir + "/../examples",
        exe_dir + "/../../examples",
        exe_dir + "/../../../examples",
        "examples",
    };
    for (const std::string& c : cand)
        if (dir_exists(c) && has_any_points2(c)) return real_path_or(c);
    return {};
}

std::wstring macos_models_root()
{
    if (const char* e = getenv("FURY_MODELS_DIR")) if (*e) return fury_wide(e);
    // Prefer a local repo models/ folder when running directly from a checkout and it already has models.
    const std::string exe_dir = dir_of(macos_exe_path());
    const std::string local_cand[] = {
        exe_dir + "/models",
        exe_dir + "/../../models",
        exe_dir + "/../../../models",
    };
    for (const std::string& c : local_cand)
        if (dir_exists(c) && has_any_points2(c)) return fury_wide(real_path_or(c));
    const std::string app_models = macos_app_support_dir() + "/models";
    mkdir_p(app_models);
    seed_examples_if_empty(app_models);
    return fury_wide(app_models);
}

bool macos_login_item_enabled()
{
    const std::string p = launch_agent_path();
    return !p.empty() && file_exists(p);
}

bool macos_set_login_item(bool on)
{
    const std::string p = launch_agent_path();
    if (p.empty()) return false;
    if (!on) {
        if (!file_exists(p)) return true;
        return unlink(p.c_str()) == 0;
    }
    const std::string exe = macos_exe_path();
    if (exe.empty()) return false;
    mkdir_p(dir_of(p));
    const std::string tmp = p + ".new";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const std::string plist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "    <key>Label</key>\n"
        "    <string>dev.furia.lwp</string>\n"
        "    <key>ProgramArguments</key>\n"
        "    <array>\n"
        "        <string>" + xml_escape(exe) + "</string>\n"
        "    </array>\n"
        "    <key>RunAtLoad</key>\n"
        "    <true/>\n"
        "    <key>ProcessType</key>\n"
        "    <string>Interactive</string>\n"
        "</dict>\n"
        "</plist>\n";
    bool ok = fwrite(plist.data(), 1, plist.size(), f) == plist.size();
    ok = fclose(f) == 0 && ok;
    if (ok) ok = rename(tmp.c_str(), p.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    return ok;
}
