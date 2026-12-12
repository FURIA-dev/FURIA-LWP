// FURIA-LWP (furia-lwp.exe): the animated desktop background. A window behind the
// desktop icons (a child of the shell's WorkerW, or from 24H2 of Progman:
// find_wallpaper_parent) on the primary monitor,
// drawn by the Player. 60 fps always (the 30 fps item was removed 11-26).
// The tray menu (since 11-28): the two pause options, the music source,
// Settings... and Exit. The settings window (settings_window.h, its own
// thread) holds the rest, applied without a restart at the next frame:
//   Resolution: 720p / 1080p, the game's own frame at that display height
//     (default 720p; 1080p greyed out when its record is missing). A change
//     tears the player down and prepares the other record, in this process
//     (the logic starts again, as the tray's switch always did).
//   Glitch effect: draw the sub-effect scripts' passes (default on, the
//     game's, since 11-27; greyed out when the record playing is not a
//     spliced one). The logic runs the scripts either way, so toggling
//     changes only what is drawn, from the next frame.
//   [effects]: FuryScene::update_effects in place; glow, band, scanlines and
//     bloom by a new player and scene that take over the logic, exposure
//     and targets of the old ones (FuryScene::adopt, Player::adopt_targets;
//     a pause of ~0.3 s), so the animation runs on.
//   PC audio response: at once.
//   Models ([models], the window's tree): the files the entries give under
//     the model root (models/ beside the exe or one up; fury_models.h), all
//     resident, every one equally likely (FuryScene::load_models). A change
//     of the files is a new player and scene as for a shape key; the logic
//     keeps its current and next model where the new set has them, else
//     draws new ones at once. Fallbacks: the default (Fury) when the entries
//     give no file or none loads, then the 19 of <envsettings>/points2.
//     FURY_LOG lists the set at start and on each change.
//   Colours ([colours], fury_logic.h FuryColours): the game's, a hue shift of
//     both, or two colours of the user's; in place (FuryScene::update_effects),
//     the particle constants of the next frame.
//   Start with Windows: the Run key, written by the window.
//   --settings opens the window at start. Tests: FURY_SETTINGS_SHOT=<png>
//   (the window captured, then exit; FURY_SETTINGS_DPI=<dpi> lays it out at
//   that DPI; nothing written), FURY_SETTINGS_ACTIONS=<script>
//   (settings_window.h settings_actions; log to FURY_SETTINGS_LOG;
//   FURY_SETTINGS_HEADLESS=1: no wallpaper, the window alone; "exit" in the
//   script ends the program), FURY_SETTINGS_INI=<file> in place of
//   the resolved one, FURY_RUN_VALUE=<name> in place of the Run value's name,
//   FURY_LOG=<file>: one line per live change.
// The tray:
//   Pause when an app is fullscreen
//   Pause when the desktop is covered
//   Music: the menu theme (recorded): the Fury menu theme's analyser blocks
//     (GAME_DERIVED_do_not_share/eq/fury_menu_eq.bin, FuryMenuTheme) looped
//     by wall-clock time through the game's normaliser, silently (the
//     default when the table is there; greyed out when it is not);
//     PC audio: what the PC is playing (music.h); none (pinned): every band
//     at Music Pulse Base, the pin's value (the default without the table).
//     The widget reads any of them a frame late, then its peaks and pulse.
// Paused, it does no GPU work and wakes four times a second to look again.
//   furia-lwp [frame.rec frame.spv fury.envsettings]   (data: see "data" below)
// Settings: settings.ini beside the exe (resolve_settings_path); [effects] holds the effect
// toggles (fury_scene.h FuryEffects). Keys the program does not know are left
// as they are (WritePrivateProfileString writes only its own).
#include "fury_models.h"
#include "fury_scene.h"
#include "music.h"
#include "settings_window.h"

#include <windows.h>
#include <cwctype>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shellscalingapi.h>

#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// ---- settings ---------------------------------------------------------------

struct Settings {
    int fps = 60;
    int res = 0;             // 0 = Auto (match monitor), or 720, 1080, 1440, 2160, 2880
    bool glitch = true;      // draw the sub-effect (FuryScene::show_fx); the game's: on (the user, 11-27)
    // [effects]: the effect toggles (fury_scene.h FuryEffects; all on, the
    // game's, by default). The settings window changes them live; a change
    // in the file by hand applies at the next start. fx.glitch is not used
    // (`glitch` is).
    FuryEffects fx;
    bool pause_fullscreen = true;
    bool pause_covered = true;
    // the band source: kMusicMenu, kMusicPc or kMusicNone; -1 until loaded
    // (the default: the menu theme if its table is there, else none)
    int music = -1;
    // [music] pc_response: PC audio only, bands 10..12 raised to this power
    // (music.h FuryPcMusic::set_response). 1 = the game's; default 2 (the
    // user, 11-28). The settings window's slider: 1.0 .. 4.0.
    float pc_response = 2.0f;
    // [models]: the model set, entries relative to the model root
    // (fury_models.h; default: Fury, the game's 19 ships).
    std::vector<std::wstring> models = fury_models_default();
    // [models] hold_seconds: the least time a model stays current
    // (FuryBackdrop::set_hold; 0, the default, the game's). Live, in place.
    float hold = 0.0f;
    // [models] morph_wait_seconds: the least time between morph shots
    // (FuryBackdrop::set_morph_wait; 0, the default, the game's). Live, in place.
    float morph_wait = 0.0f;
};
enum { kMusicMenu = 0, kMusicPc = 1, kMusicNone = 2 };
static bool g_has_theme = false;   // the menu theme's table loaded

// The settings file, resolved once at start (resolve_settings_path).
static std::wstring g_settings_path;
static std::wstring settings_path() { return g_settings_path; }
static void live_log(const char* fmt, ...);

// The pre-move location: %APPDATA% (the variable first, so tests can point
// it elsewhere; else the known folder)\FuryBackground\settings.ini.
static std::wstring appdata_settings_path()
{
    std::wstring dir;
    if (const wchar_t* e = _wgetenv(L"APPDATA")) dir = e;
    if (dir.empty()) {
        wchar_t* appdata = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) dir = appdata;
        CoTaskMemFree(appdata);
    }
    return dir + L"\\FuryBackground\\settings.ini";
}

static bool file_exists(const std::wstring& p)
{
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// The settings file, in this order:
//   1. FURY_SETTINGS_INI (tests; also how the settings window's preview,
//      a child process, is handed the wallpaper's choice);
//   2. settings.ini beside the exe, when that folder takes writes (an
//      existing file opened for write; else a probe file created and deleted
//      on close). None there and one in %APPDATA%\FuryBackground\: copied
//      beside the exe once (never over a file), the old one left in place;
//   3. %APPDATA%\FuryBackground\settings.ini, when the exe's folder takes no
//      writes (logged).
// may_write false (a preview started by hand): nothing probed or copied;
// beside the exe if there is one, else %APPDATA%'s if there is one.
static void resolve_settings_path(bool may_write)
{
    if (const wchar_t* e = _wgetenv(L"FURY_SETTINGS_INI")) if (*e) { g_settings_path = e; return; }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir = dir.substr(0, dir.find_last_of(L"\\/"));
    const std::wstring beside = dir + L"\\settings.ini", old = appdata_settings_path();
    if (!may_write) {
        g_settings_path = file_exists(beside) || !file_exists(old) ? beside : old;
        return;
    }
    bool writable;
    if (file_exists(beside)) {
        HANDLE h = CreateFileW(beside.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        writable = h != INVALID_HANDLE_VALUE;
        if (writable) CloseHandle(h);
    } else {
        HANDLE h = CreateFileW((dir + L"\\settings.ini.write-test").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        writable = h != INVALID_HANDLE_VALUE;
        if (writable) CloseHandle(h);
        if (writable && file_exists(old)) {
            if (CopyFileW(old.c_str(), beside.c_str(), TRUE))
                live_log("furia-lwp: settings copied from %s to %s (the old file left in place)\n", fury_utf8(old).c_str(),
                         fury_utf8(beside).c_str());
            else writable = file_exists(beside);   // lost a race to another copy: that one is used
        }
    }
    if (writable) g_settings_path = beside;
    else {
        g_settings_path = old;
        live_log("furia-lwp: %s takes no writes: settings in %s\n", fury_utf8(dir).c_str(), fury_utf8(old).c_str());
    }
}

// [models] in settings.ini:
//   count=<n>
//   model1=<entry> .. model<n>=<entry>
// Entries relative to the model root, '/' between parts: a folder for every
// model under it, a file with its .points2. Bytes outside printable ASCII,
// and '%', are written %XX (UTF-8), so any name survives an ini in any code
// page. No count (no section: an ini from before): the default, Fury.
static std::wstring ini_encode(const std::wstring& w)
{
    const std::string u = fury_utf8(w);
    std::wstring o;
    for (unsigned char c : u) {
        if (c >= 0x20 && c < 0x7F && c != '%') o += (wchar_t)c;
        else { wchar_t b[4]; swprintf(b, 4, L"%%%02X", c); o += b; }
    }
    return o;
}

static std::wstring ini_decode(const std::wstring& w)
{
    std::string u;
    for (size_t i = 0; i < w.size(); i++) {
        if (w[i] == L'%' && i + 2 < w.size() && iswxdigit(w[i + 1]) && iswxdigit(w[i + 2])) {
            u += (char)wcstol(w.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else if (w[i] < 0x80) u += (char)w[i];
        else u += fury_utf8(std::wstring(1, w[i]));   // typed in by hand
    }
    return fury_wide(u);
}

static std::vector<std::wstring> load_models_ini(const std::wstring& p)
{
    const int n = GetPrivateProfileIntW(L"models", L"count", -1, p.c_str());
    if (n < 0) return fury_models_default();
    std::vector<std::wstring> out;
    for (int i = 1; i <= n && i <= 100000; i++) {
        wchar_t b[2048] = {};
        GetPrivateProfileStringW(L"models", (L"model" + std::to_wstring(i)).c_str(), L"", b, 2048, p.c_str());
        const std::wstring e = fury_models_norm(ini_decode(b));
        if (!e.empty()) out.push_back(e);
    }
    return out;   // may be empty: the default then (model_set)
}

static void save_models_ini(const std::wstring& p, const std::vector<std::wstring>& models, float hold, float morph_wait)
{
    WritePrivateProfileStringW(L"models", nullptr, nullptr, p.c_str());   // the section anew
    WritePrivateProfileStringW(L"models", L"count", std::to_wstring(models.size()).c_str(), p.c_str());
    for (size_t i = 0; i < models.size(); i++)
        WritePrivateProfileStringW(L"models", (L"model" + std::to_wstring(i + 1)).c_str(), ini_encode(models[i]).c_str(),
                                   p.c_str());
    wchar_t h[32];
    swprintf(h, 32, L"%g", (double)hold);
    WritePrivateProfileStringW(L"models", L"hold_seconds", h, p.c_str());
    swprintf(h, 32, L"%g", (double)morph_wait);
    WritePrivateProfileStringW(L"models", L"morph_wait_seconds", h, p.c_str());
}

static int parse_win_res(const wchar_t* raw)
{
    std::wstring s = raw ? raw : L"";
    size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t')) a++;
    size_t b = s.size();
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) b--;
    s = s.substr(a, b - a);
    for (wchar_t& c : s) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    if (s.empty() || s == L"auto" || s == L"native" || s == L"0") return 0;
    if (s == L"4k") return 2160;
    if (s == L"5k") return 2880;
    const int v = _wtoi(s.c_str());
    if (v <= 0) return 0;
    if (v <= 720) return 720;
    if (v <= 1080) return 1080;
    if (v <= 1440) return 1440;
    if (v <= 2160) return 2160;
    return 2880;
}

static Settings load_settings()
{
    const std::wstring p = settings_path();
    Settings s;
    // 60 only (the user, 11-26): the game's 30 fps mode is another post chain
    // (docs/background_logic.md), not this one at half rate. A saved 30 is ignored.
    s.fps = 60;
    {
        wchar_t rb[32] = {};
        GetPrivateProfileStringW(L"display", L"resolution", L"auto", rb, 32, p.c_str());
        s.res = parse_win_res(rb);
    }
    s.glitch = GetPrivateProfileIntW(L"display", L"glitch", 1, p.c_str()) != 0;
    for (int i = 0; FuryEffects::kKeys[i]; i++) {
        const std::string k = FuryEffects::kKeys[i];
        if (k == "glitch") continue;
        const std::wstring w(k.begin(), k.end());
        s.fx.set(k, GetPrivateProfileIntW(L"effects", w.c_str(), s.fx.get(k) ? 1 : 0, p.c_str()) != 0);
    }
    // [colours] (fury_logic.h FuryColours::set_ini): a key missing or not
    // understood keeps the default (the game's colours).
    for (int i = 0; FuryColours::kIniKeys[i]; i++) {
        const std::string k = FuryColours::kIniKeys[i];
        wchar_t b[128] = {};
        GetPrivateProfileStringW(L"colours", std::wstring(k.begin(), k.end()).c_str(), L"", b, 128, p.c_str());
        char n[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, b, -1, n, sizeof n, nullptr, nullptr);
        if (*n) s.fx.colours.set_ini(k, n);
    }
    s.pause_fullscreen = GetPrivateProfileIntW(L"pause", L"fullscreen", 1, p.c_str()) != 0;
    s.pause_covered = GetPrivateProfileIntW(L"pause", L"covered", 1, p.c_str()) != 0;
    // [music] source=menu|pc|none; before 11-26 pc=1 (PC audio) or pc=0 (the
    // pin, then the only other choice: taken as no choice, the default).
    wchar_t src[16] = {};
    GetPrivateProfileStringW(L"music", L"source", L"", src, 16, p.c_str());
    s.music = !wcscmp(src, L"menu") ? kMusicMenu : !wcscmp(src, L"pc") ? kMusicPc : !wcscmp(src, L"none") ? kMusicNone
            : GetPrivateProfileIntW(L"music", L"pc", 0, p.c_str()) != 0 ? kMusicPc : -1;
    wchar_t resp[16] = {};
    GetPrivateProfileStringW(L"music", L"pc_response", L"2", resp, 16, p.c_str());
    const float e = (float)_wtof(resp);
    s.pc_response = e >= 0.25f && e <= 8.0f ? e : 2.0f;
    s.models = load_models_ini(p);
    {
        wchar_t h[32] = {};
        GetPrivateProfileStringW(L"models", L"hold_seconds", L"0", h, 32, p.c_str());
        const float v = (float)_wtof(h);
        s.hold = v > 0.0f && v <= 86400.0f ? v : 0.0f;
        GetPrivateProfileStringW(L"models", L"morph_wait_seconds", L"0", h, 32, p.c_str());
        const float w = (float)_wtof(h);
        s.morph_wait = w > 0.0f && w <= 86400.0f ? w : 0.0f;
    }
    return s;
}

static void save_settings(const Settings& s)
{
    const std::wstring p = settings_path();
    CreateDirectoryW(p.substr(0, p.find_last_of(L"\\/")).c_str(), nullptr);
    WritePrivateProfileStringW(L"display", L"fps", s.fps == 30 ? L"30" : L"60", p.c_str());
    {
        const std::wstring r = s.res <= 0 ? L"auto" : std::to_wstring(s.res);
        WritePrivateProfileStringW(L"display", L"resolution", r.c_str(), p.c_str());
    }
    WritePrivateProfileStringW(L"display", L"glitch", s.glitch ? L"1" : L"0", p.c_str());
    WritePrivateProfileStringW(L"pause", L"fullscreen", s.pause_fullscreen ? L"1" : L"0", p.c_str());
    WritePrivateProfileStringW(L"pause", L"covered", s.pause_covered ? L"1" : L"0", p.c_str());
    WritePrivateProfileStringW(L"music", L"source", s.music == kMusicMenu ? L"menu" : s.music == kMusicPc ? L"pc" : L"none",
                               p.c_str());
    WritePrivateProfileStringW(L"music", L"pc", nullptr, p.c_str());   // the old key
    wchar_t resp[16];
    swprintf(resp, 16, L"%g", (double)s.pc_response);
    WritePrivateProfileStringW(L"music", L"pc_response", resp, p.c_str());
    // [effects], as the settings window last applied them.
    for (int i = 0; FuryEffects::kKeys[i]; i++) {
        const std::string k = FuryEffects::kKeys[i];
        if (k == "glitch") continue;
        const std::wstring w(k.begin(), k.end());
        WritePrivateProfileStringW(L"effects", w.c_str(), s.fx.get(k) ? L"1" : L"0", p.c_str());
    }
    // [colours]: every key, whatever the mode (the other modes' values kept).
    for (int i = 0; FuryColours::kIniKeys[i]; i++) {
        const std::string k = FuryColours::kIniKeys[i], v = s.fx.colours.ini_value(k);
        WritePrivateProfileStringW(L"colours", std::wstring(k.begin(), k.end()).c_str(), std::wstring(v.begin(), v.end()).c_str(),
                                   p.c_str());
    }
    save_models_ini(p, s.models, s.hold, s.morph_wait);
}

// ---- the desktop ------------------------------------------------------------

// Where the window goes. Progman, sent 0x052C, lays the desktop out one of two
// ways:
//   classic (Windows 10, 11 before 24H2): the icons (SHELLDLL_DefView) move
//     into a top-level WorkerW, and a second top-level WorkerW behind it paints
//     the wallpaper: ours is a child of that one.
//   24H2 and later: Progman (WS_EX_NOREDIRECTIONBITMAP) keeps the DefView and a
//     WorkerW as its own children: ours is a layered child of Progman (alpha
//     255), placed just below the DefView, the WorkerW below ours. The shell
//     may reshuffle them; attach_check puts them back (the 250 ms check).
// Told apart by a DefView among Progman's children. FURY_ATTACH=classic|progman
// forces one (tests; progman on the classic layout also hides the wallpaper
// WorkerW, which would cover Progman, and shows it again at exit;
// FURY_ATTACH_LAYERED=0 leaves the layered style out). --attach-log, or
// FURY_ATTACH_LOG=<file>: the Windows build, the choice and the windows around
// ours (classes, styles, rectangles; no titles), into attach.log beside the exe.
struct Attach {
    bool progman = false;       // the 24H2 attach
    bool layered = false;
    HWND shell = nullptr;       // Progman
    HWND defview = nullptr;     // Progman's SHELLDLL_DefView (24H2)
    HWND worker = nullptr;      // Progman's WorkerW (24H2)
    HWND parent = nullptr;
    HWND hidden = nullptr;      // FURY_ATTACH=progman on the classic layout: the wallpaper WorkerW, hidden
    int replaced = 0;           // times attach_check placed the windows again
};
static Attach g_attach;
static FILE* g_attach_log = nullptr;

static void alog(const char* fmt, ...)
{
    if (!g_attach_log) return;
    // Each line: seconds since this process started.
    static bool line_start = true;
    if (line_start) {
        FILETIME c, x, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u);
        FILETIME n;
        GetSystemTimeAsFileTime(&n);
        const ULONGLONG t0 = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime, t1 = ((ULONGLONG)n.dwHighDateTime << 32) | n.dwLowDateTime;
        fprintf(g_attach_log, "[%7.3f] ", (t1 - t0) / 1e7);
    }
    line_start = fmt[0] && fmt[strlen(fmt) - 1] == '\n';
    va_list a;
    va_start(a, fmt);
    vfprintf(g_attach_log, fmt, a);
    va_end(a);
    fflush(g_attach_log);
}

static void alog_window(HWND h, HWND ours = nullptr)
{
    wchar_t w[64] = {};
    char cls[64] = {};
    GetClassNameW(h, w, 64);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, cls, sizeof cls, nullptr, nullptr);
    RECT r{};
    GetWindowRect(h, &r);
    alog("%p %s style %08lx ex %08lx %s rect (%ld,%ld)-(%ld,%ld)%s\n", (void*)h, cls, (unsigned long)GetWindowLongPtrW(h, GWL_STYLE),
         (unsigned long)GetWindowLongPtrW(h, GWL_EXSTYLE), IsWindowVisible(h) ? "visible" : "hidden", r.left, r.top, r.right, r.bottom,
         h == ours ? " (ours)" : "");
}

// Progman and its children (top first), the top-level WorkerWs, our window.
static void attach_dump(const char* when, HWND ours)
{
    if (!g_attach_log) return;
    alog("-- %s\n", when);
    HWND pm = FindWindowW(L"Progman", nullptr);
    alog("Progman: ");
    if (pm) alog_window(pm); else alog("none\n");
    int i = 0;
    for (HWND c = pm ? GetWindow(pm, GW_CHILD) : nullptr; c; c = GetWindow(c, GW_HWNDNEXT)) { alog("  child %d: ", i++); alog_window(c, ours); }
    for (HWND w = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr); w; w = FindWindowExW(nullptr, w, L"WorkerW", nullptr)) {
        bool below = false;   // below Progman among the top-level windows
        for (HWND t = GetWindow(w, GW_HWNDPREV); t && !below; t = GetWindow(t, GW_HWNDPREV)) below = t == pm;
        alog("top-level WorkerW (%s Progman, %s DefView): ", below ? "below" : "above",
             FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr) ? "holds the" : "no");
        alog_window(w);
        int j = 0;
        for (HWND c = GetWindow(w, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) { alog("  child %d: ", j++); alog_window(c, ours); }
    }
    if (!ours) return;
    if (!IsWindow(ours)) { alog("ours: destroyed\n"); return; }
    alog("ours: "); alog_window(ours);
    HWND p = GetParent(ours);
    alog("  parent: "); if (p) alog_window(p); else alog("none\n");
    int z = 0;
    for (HWND t = GetWindow(ours, GW_HWNDPREV); t; t = GetWindow(t, GW_HWNDPREV)) z++;
    alog("  z-position among its siblings: %d (0 = top)\n", z);
    if (HWND t = GetWindow(ours, GW_HWNDPREV)) { alog("  above ours: "); alog_window(t); }
    if (HWND t = GetWindow(ours, GW_HWNDNEXT)) { alog("  below ours: "); alog_window(t); }
}

// The Windows build (RtlGetVersion: the true one, whatever the manifest), the
// update build revision and the display version from the registry.
static void alog_windows_version()
{
    RTL_OSVERSIONINFOW v{ sizeof v };
    typedef LONG(WINAPI * Get)(RTL_OSVERSIONINFOW*);
    if (Get f = (Get)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) f(&v);
    DWORD ubr = 0, n = sizeof ubr;
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &n);
    wchar_t dv[32] = {};
    n = sizeof dv;
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"DisplayVersion", RRF_RT_REG_SZ, nullptr, dv, &n);
    char d[32] = {};
    WideCharToMultiByte(CP_UTF8, 0, dv, -1, d, sizeof d, nullptr, nullptr);
    alog("Windows %lu.%lu.%lu.%lu (%s)\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber, ubr, d);
}

static HWND find_wallpaper_parent()
{
    HWND progman = FindWindowW(L"Progman", nullptr);
    DWORD_PTR r;
    const BOOL answered0 = SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &r) != 0;
    alog("0x052C to Progman: %s\n", answered0 ? "answered" : "timed out");
    attach_dump("after 0x052C", nullptr);
    g_attach.shell = progman;
    g_attach.defview = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    const char* e = getenv("FURY_ATTACH");
    const bool classic = e && !strcmp(e, "classic"), forced = e && !strcmp(e, "progman");
    // A shell just started (Explorer restarted) may not split yet: Progman
    // keeps the DefView on the classic layout too, and does not answer for
    // a while (11-29: ~18 s after a restart on this machine). Unless
    // Progman is the 24H2 one (WS_EX_NOREDIRECTIONBITMAP), 0x052C again
    // every 250 ms until the DefView leaves it, or Progman has answered 20
    // times and kept it (24H2 after all), or 60 s. Never on an Explorer
    // long running (the first 0x052C splits it).
    if (g_attach.defview && !classic && !forced && !(GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP)) {
        const ULONGLONG t0 = GetTickCount64();
        int answered = 0, unanswered = 0;
        while (answered < 20 && GetTickCount64() - t0 < 60000 && FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr)) {
            Sleep(250);
            if (SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &r)) answered++; else unanswered++;
        }
        g_attach.defview = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        alog("Progman without WS_EX_NOREDIRECTIONBITMAP held the DefView: 0x052C again, %d answered, %d timed out, %.1f s: DefView %s\n",
             answered, unanswered, (GetTickCount64() - t0) / 1000.0, g_attach.defview ? "still in Progman" : "moved out");
        attach_dump("after 0x052C again", nullptr);
    }
    g_attach.worker = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    g_attach.progman = forced || (!classic && g_attach.defview);
    const char* l = getenv("FURY_ATTACH_LAYERED");
    g_attach.layered = g_attach.progman && !(l && !strcmp(l, "0"));
    // The classic layout's wallpaper WorkerW: the first visible top-level one
    // without the icons after the one holding them (a hidden 0x0 WorkerW may
    // sit between, 11-29).
    HWND worker = nullptr;
    EnumWindows([](HWND top, LPARAM out) -> BOOL {
        if (FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr)) {
            HWND w = FindWindowExW(nullptr, top, L"WorkerW", nullptr);
            while (w && (!IsWindowVisible(w) || FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr)))
                w = FindWindowExW(nullptr, w, L"WorkerW", nullptr);
            *(HWND*)out = w;
        }
        return TRUE;
    }, (LPARAM)&worker);
    alog("FURY_ATTACH %s; Progman %s DefView child; classic wallpaper WorkerW %p: %s attach%s%s\n", e ? e : "(auto)",
         g_attach.defview ? "has a" : "has no",(void*)worker, g_attach.progman ? "progman (24H2)" : "classic",
         e && (classic || forced) ? ", forced" : "", g_attach.progman ? (g_attach.layered ? ", layered" : ", NOT layered") : "");
    if (!g_attach.progman) return g_attach.parent = worker ? worker : progman;
    if (forced && !g_attach.defview) {   // the test on the classic layout: Progman uncovered
        // The visible top-level WorkerW without the icons (the wallpaper's;
        // not `worker`, which may be a hidden one that sits between).
        for (HWND w = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr); w; w = FindWindowExW(nullptr, w, L"WorkerW", nullptr))
            if (IsWindowVisible(w) && !FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr)) { g_attach.hidden = w; break; }
        if (g_attach.hidden) ShowWindow(g_attach.hidden, SW_HIDE);
        alog("forced on the classic layout: wallpaper WorkerW %p hidden until exit\n", (void*)g_attach.hidden);
    }
    return g_attach.parent = progman;
}

// The 24H2 order: ours just below Progman's DefView, its WorkerW below ours
// (forced on the classic layout: ours on top of Progman's children).
static void attach_place(HWND ours)
{
    const UINT f = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
    SetWindowPos(ours, g_attach.defview ? g_attach.defview : HWND_TOP, 0, 0, 0, 0, f);
    if (g_attach.worker) SetWindowPos(g_attach.worker, ours, 0, 0, 0, 0, f);
}

// The 250 ms check, the 24H2 attach only: the shell's windows found again (a
// 0x052C from another program may make them anew), and placed again when
// the order is not ours. A few FindWindowEx / GetWindow calls.
static void attach_check(HWND ours)
{
    if (!g_attach.progman || !g_attach.defview || !IsWindow(ours)) return;
    HWND dv = FindWindowExW(g_attach.shell, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!dv) return;
    g_attach.defview = dv;
    g_attach.worker = FindWindowExW(g_attach.shell, nullptr, L"WorkerW", nullptr);
    if (GetWindow(ours, GW_HWNDPREV) == dv && (!g_attach.worker || GetWindow(ours, GW_HWNDNEXT) == g_attach.worker)) return;
    attach_place(ours);
    if (++g_attach.replaced <= 8) {
        char b[64];
        snprintf(b, sizeof b, "order changed, placed again (%d)", g_attach.replaced);
        attach_dump(b, ours);
    }
}

static bool is_shell_window(HWND h)
{
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    return !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW");
}

static RECT window_bounds(HWND h)
{
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(h, &r);
    return r;
}

// An app fills its monitor: the shell says so (D3D fullscreen, presentation
// mode, a fullscreen window), or the foreground window covers its monitor.
static bool app_fullscreen()
{
    QUERY_USER_NOTIFICATION_STATE q;
    if (SUCCEEDED(SHQueryUserNotificationState(&q)) &&
        (q == QUNS_BUSY || q == QUNS_RUNNING_D3D_FULL_SCREEN || q == QUNS_PRESENTATION_MODE))
        return true;
    HWND fg = GetForegroundWindow();
    if (!fg || is_shell_window(fg) || IsIconic(fg)) return false;
    MONITORINFO mi{ sizeof mi };
    if (!GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    const RECT r = window_bounds(fg);
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top &&
           r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
}

// Nothing of `area` shows: the visible, uncloaked top-level windows above
// the desktop cover all of it.
static bool desktop_covered(const RECT& area)
{
    struct Ctx { HRGN left; } ctx{ CreateRectRgnIndirect(&area) };
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        Ctx* c = (Ctx*)p;
        if (!IsWindowVisible(h) || IsIconic(h) || is_shell_window(h)) return TRUE;
        BOOL cloaked = FALSE;
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
        if (cloaked) return TRUE;
        const RECT r = window_bounds(h);
        if (r.right <= r.left || r.bottom <= r.top) return TRUE;
        HRGN w = CreateRectRgnIndirect(&r);
        CombineRgn(c->left, c->left, w, RGN_DIFF);
        DeleteObject(w);
        RECT box;
        return GetRgnBox(c->left, &box) != NULLREGION;   // stop once nothing is left
    }, (LPARAM)&ctx);
    RECT box;
    const bool covered = GetRgnBox(ctx.left, &box) == NULLREGION;
    DeleteObject(ctx.left);
    return covered;
}

// ---- tray menu --------------------------------------------------------------

enum { ID_PAUSE_FULLSCREEN = 1, ID_PAUSE_COVERED, ID_MUSIC_MENU, ID_MUSIC_PC, ID_MUSIC_NONE, ID_SETTINGS, ID_EXIT };
static const UINT WM_TRAY = WM_APP + 1;
static const UINT WM_TEST_EXIT = WM_APP + 2;   // FURY_SETTINGS_ACTIONS' "exit"
// g_settings: written by this (the main, render) thread only, under g_lock;
// the settings window's thread reads it under g_lock and hands its changes
// over in g_req (and writes settings.ini with them, under g_lock), which this
// thread takes between frames (take_request).
static Settings g_settings;
static CRITICAL_SECTION g_lock;
struct Request { bool pending = false; SettingsView v; bool music_changed = false; };
static Request g_req;
static bool g_has_fx = false;     // the record playing is a spliced one (FuryScene::has_fx)
static FuryEnv g_env_colours;     // the envsettings' Particle Colour and Ramp Colour (the window's swatches)
static bool g_has_env_colours = false;
static bool g_has_1080 = false;   // a 1080p record was found (and has not failed to prepare)
static int g_res = 1080;          // the height playing
static uint32_t g_mon_w = 1920, g_mon_h = 1080;   // primary monitor physical pixels
static bool g_discrete_gpu = true;                // discrete GPU allows Auto up to 5K; iGPU caps Auto at 1440p

static void resolve_win_resolution(int setting_res, uint32_t mon_w, uint32_t mon_h, bool discrete_gpu,
                                   bool has_1080, bool preview, uint32_t& out_w, uint32_t& out_h, bool& use_1080)
{
    auto round4 = [](uint32_t x) { return (x + 3u) & ~3u; };
    if (!has_1080 || setting_res == 720) {
        use_1080 = false; out_w = 1280; out_h = 720; return;
    }
    if (setting_res > 0) {
        uint32_t h = (uint32_t)setting_res;
        if (h < 1080u) h = 1080u;
        if (h > 2880u) h = 2880u;
        h = round4(h);
        out_h = h;
        out_w = round4((h * 16u + 4u) / 9u);
        use_1080 = true;
        return;
    }
    if (preview) {
        use_1080 = true; out_w = 1920; out_h = 1080; return;
    }
    uint32_t need_h = mon_h;
    const uint32_t from_w = (mon_w * 9u + 15u) / 16u;
    if (from_w > need_h) need_h = from_w;
    if (!mon_w || !mon_h) need_h = 1080u;
    if (need_h <= 900u) {
        use_1080 = false; out_w = 1280; out_h = 720; return;
    }
    const uint32_t cap = discrete_gpu ? 2880u : 1440u;
    uint32_t h = need_h;
    if (h < 1080u) h = 1080u;
    if (h > cap) h = cap;
    h = round4(h);
    out_h = h;
    out_w = round4((h * 16u + 4u) / 9u);
    use_1080 = true;
}
static std::atomic<bool> g_quit{ false };
static bool g_open_settings = false;   // --settings: open the window once the first record plays
static std::atomic<bool> g_playing{ false };   // a record has played (FURY_SETTINGS_ACTIONS waits for it)
// The model root (the project's models/, beside the exe or one folder up;
// empty if none) and the folder of the 19 ships the wallpaper read before it
// (<envsettings' folder>/points2), the last fallback. Set at start.
static std::wstring g_model_root;
static std::string g_legacy_points2;
// No model to play (wait_for_models): the settings window's status line.
static const wchar_t* const kNoModelsHint =
    L"No models yet: extract the game's with extract_game_models, or convert your own with convert_model.";
static std::atomic<bool> g_no_models{ false };
// The wait ended by an Apply: play() puts the models loaded on the window's
// status line (settings_set_status).
static bool g_status_on_load = false;
// --preview <file>: this process is a preview (see wWinMain); its window.
static bool g_preview = false;
// Saver windows use the independent preview host path, with the normal model set.
static bool g_saver = false, g_saver_config = false;
static HWND g_saver_parent = nullptr;
static POINT g_saver_mouse{};
static ULONGLONG g_saver_started = 0;
static std::wstring g_preview_file;
static bool g_preview_bad = false;   // the file was rejected: no retry at 720p
static const wchar_t* const kPreviewClass = L"FURIA-LWP.Preview";
static const wchar_t* const kPreviewClassOld = L"FuryBackgroundPreview";   // a pre-rename build's (same message)
static const UINT WM_PREVIEW_CLOSE = WM_APP + 5;   // a newer preview asks this one to close

static void merge(Settings& s, const Request& r)
{
    s.res = r.v.res;
    s.glitch = r.v.glitch;
    s.fx = r.v.fx;
    s.pc_response = r.v.pc_response;
    s.models = r.v.models;
    s.hold = r.v.hold_seconds;
    s.morph_wait = r.v.morph_wait_seconds;
    if (r.music_changed) s.music = r.v.music;
}

// The settings window's side (its thread).
static SettingsView host_current()
{
    EnterCriticalSection(&g_lock);
    Settings s = g_settings;
    if (g_req.pending) merge(s, g_req);
    LeaveCriticalSection(&g_lock);
    SettingsView v;
    v.res = s.res; v.glitch = s.glitch; v.fx = s.fx; v.pc_response = s.pc_response; v.music = s.music;
    v.models = s.models;
    v.hold_seconds = s.hold;
    v.morph_wait_seconds = s.morph_wait;
    return v;
}

static void host_apply(const SettingsView& v, bool music_changed)
{
    EnterCriticalSection(&g_lock);
    Request r{ true, v, music_changed };
    if (g_req.pending && g_req.music_changed && !music_changed) { r.v.music = g_req.v.music; r.music_changed = true; }
    g_req = r;
    Settings s = g_settings;
    merge(s, g_req);
    save_settings(s);
    LeaveCriticalSection(&g_lock);
}

static SettingsHost settings_host()
{
    SettingsHost h;
    h.has_1080 = g_has_1080; h.has_fx = g_has_fx; h.has_theme = g_has_theme;
    uint32_t aw = 1280, ah = 720; bool a1080 = false;
    resolve_win_resolution(0, g_mon_w, g_mon_h, g_discrete_gpu, g_has_1080, false, aw, ah, a1080);
    h.display_w = g_mon_w; h.display_h = g_mon_h;
    h.auto_w = aw; h.auto_h = ah;
    if (!g_has_1080) {
        h.res_hint = L"1080p data not found: playing 720p (2\x00D7 MSAA).";
    } else {
        const std::wstring mon = std::to_wstring(g_mon_w) + L"\x00D7" + std::to_wstring(g_mon_h);
        const std::wstring rec = std::to_wstring(aw) + L"\x00D7" + std::to_wstring(ah);
        if (ah >= 2160)
            h.res_hint = L"Monitor " + mon + L" \x2014 Auto matches at " + rec + L". Try 1440p or 1080p for lower GPU power.";
        else if (ah >= 1440)
            h.res_hint = L"Monitor " + mon + L" \x2014 Auto matches at " + rec + L". Try 1080p for lower power or 4K to supersample.";
        else if (a1080)
            h.res_hint = L"Monitor " + mon + L" \x2014 Auto matches at " + rec + L". Pick 1440p/4K to supersample, or 720p (2\x00D7 MSAA).";
        else
            h.res_hint = L"Monitor " + mon + L" \x2014 Auto picks 720p (2\x00D7 MSAA). Pick 1080p+ to supersample.";
    }
    h.model_root = g_model_root;
    if (g_no_models) h.status = kNoModelsHint;
    h.has_game_colours = g_has_env_colours;
    memcpy(h.game_colours[0], g_env_colours.particle_colour, sizeof h.game_colours[0]);
    memcpy(h.game_colours[1], g_env_colours.ramp_colour, sizeof h.game_colours[1]);
    h.current = host_current; h.apply = host_apply;
    return h;
}

// This thread: the window's last Apply into g_settings; true if there was one.
static bool take_request()
{
    EnterCriticalSection(&g_lock);
    const bool got = g_req.pending;
    if (got) { merge(g_settings, g_req); g_req.pending = false; }
    LeaveCriticalSection(&g_lock);
    return got;
}

// ---- the shell restarting ---------------------------------------------------
// Explorer ending destroys Progman and the WorkerWs, and our window with them.
// The render loop notices (the 250 ms check, or a failed acquire / present
// against the dead window), ends play() and tears Vulkan down; wWinMain then
// waits, idle, for a new shell (TaskbarCreated, Progman) and starts this exe
// anew with the same command line (FURY_RELAUNCHED=1 in its environment: the
// attach log and present trace are appended to), after letting go of the
// single-instance mutexes. TaskbarCreated with our window alive: the tray icon
// is added again, nothing more.
static UINT g_wm_taskbar = 0;           // RegisterWindowMessageW(L"TaskbarCreated")
static bool g_taskbar = false;          // received (control_proc), taken by shell_check / wait_for_shell
static bool g_shell_lost = false;       // our window died with the shell: relaunch at exit
static bool g_relaunched = false;       // this process was started by a relaunch
static NOTIFYICONDATAW g_nid{ sizeof g_nid };

static bool shell_check(HWND ours)
{
    if (!IsWindow(ours)) {
        g_shell_lost = true;
        alog("our window is gone (Explorer ended): stopping, waiting for the shell to relaunch\n");
        live_log("furia-lwp: the desktop window is gone (Explorer ended): stopping, waiting for the shell\n");
        return true;
    }
    if (g_taskbar) {
        g_taskbar = false;
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        alog("TaskbarCreated, our window alive: tray icon added again\n");
    }
    return false;
}

// Idle until a shell is there: Progman, and after a loss also the new
// Explorer's TaskbarCreated (or 15 s of Progman, a missed broadcast), then
// 2 s to settle. Messages are handled; false when told to quit.
static bool wait_for_shell(bool after_loss)
{
    const ULONGLONG t0 = GetTickCount64();
    ULONGLONG since = 0;   // Progman seen since
    bool told = false;
    for (;;) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) g_quit = true;
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        if (g_quit) return false;
        if (g_taskbar) { g_taskbar = false; told = true; }
        const ULONGLONG now = GetTickCount64();
        if (!FindWindowW(L"Progman", nullptr)) since = 0;
        else if (!since) since = now;
        if (since && (!after_loss || told || now - since >= 15000) && now - since >= 2000) {
            alog("shell ready after %.1f s (TaskbarCreated %s)\n", (now - t0) / 1000.0, told ? "received" : "not received");
            return true;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 500, QS_ALLINPUT);
    }
}

static void relaunch()
{
    SetEnvironmentVariableW(L"FURY_RELAUNCHED", L"1");
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = GetCommandLineW();
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        alog("relaunched: pid %lu\n", pi.dwProcessId);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    } else alog("relaunch FAILED: error %lu\n", GetLastError());
}

static LRESULT CALLBACK control_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TEST_EXIT) { g_quit = true; return 0; }
    if (g_wm_taskbar && msg == g_wm_taskbar) { g_taskbar = true; return 0; }   // the shell (re)started
    if (msg == WM_TRAY && (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP)) {
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING | (g_settings.pause_fullscreen ? MF_CHECKED : 0), ID_PAUSE_FULLSCREEN,
                    L"Pause when an app is fullscreen");
        AppendMenuW(m, MF_STRING | (g_settings.pause_covered ? MF_CHECKED : 0), ID_PAUSE_COVERED,
                    L"Pause when the desktop is covered");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | (g_settings.music == kMusicMenu ? MF_CHECKED : 0) | (g_has_theme ? 0 : MF_GRAYED),
                    ID_MUSIC_MENU, L"Music: menu theme (recorded)");
        AppendMenuW(m, MF_STRING | (g_settings.music == kMusicPc ? MF_CHECKED : 0), ID_MUSIC_PC, L"Music: PC audio");
        AppendMenuW(m, MF_STRING | (g_settings.music == kMusicNone ? MF_CHECKED : 0), ID_MUSIC_NONE,
                    L"Music: none (pinned)");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, ID_SETTINGS, L"Settings...");
        AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");
        POINT pt; GetCursorPos(&pt);
        SetForegroundWindow(h);
        const int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, h, nullptr);
        DestroyMenu(m);
        if (id == ID_SETTINGS) { settings_open(settings_host()); return 0; }
        if (id == ID_EXIT) { g_quit = true; return 0; }
        if (!id) return 0;
        // A pending Apply first, so that the file written holds it too (the
        // render loop applies it at the next frame).
        EnterCriticalSection(&g_lock);
        Settings s = g_settings;
        if (g_req.pending) merge(s, g_req);
        switch (id) {
        case ID_PAUSE_FULLSCREEN: g_settings.pause_fullscreen = s.pause_fullscreen = !s.pause_fullscreen; break;
        case ID_PAUSE_COVERED: g_settings.pause_covered = s.pause_covered = !s.pause_covered; break;
        case ID_MUSIC_MENU: g_settings.music = s.music = kMusicMenu; break;
        case ID_MUSIC_PC: g_settings.music = s.music = kMusicPc; break;
        case ID_MUSIC_NONE: g_settings.music = s.music = kMusicNone; break;
        }
        if (g_req.pending && g_req.music_changed && (id == ID_MUSIC_MENU || id == ID_MUSIC_PC || id == ID_MUSIC_NONE))
            g_req.v.music = s.music;   // the tray's choice is the later one
        save_settings(s);
        LeaveCriticalSection(&g_lock);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ---- presenting -------------------------------------------------------------

struct Swap {
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkCommandBuffer> blits;   // output -> image i, recorded once
    VkCommandPool pool = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, done = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    // The preview's window: the frame letterboxed at 16:9 (bars cleared
    // black) in whatever client size; images readable for its shots.
    bool letterbox = false, readable = false;
    VkOffset3D dst0{}, dst1{};   // the frame's rectangle in the image, as last recorded
};

// The cheapest way to show `fps` frames a second on a `hz` screen, measured
// on a GTX 1660 Ti at 60 Hz (CPU, one core): FIFO 0.4% at 30 fps but 11.5%
// at 60 (the driver spins on the vblank each frame); MAILBOX 2.5% / 3.3%;
// IMMEDIATE 2.3% / 2.7%. So FIFO when a frame spans two vblanks or more,
// else MAILBOX (no tearing), else IMMEDIATE. FURY_PRESENT=0/1/2 overrides.
static VkPresentModeKHR pick_present_mode(Gpu& g, VkSurfaceKHR surf, int fps, int hz)
{
    if (const char* e = getenv("FURY_PRESENT")) return (VkPresentModeKHR)atoi(e);
    if (hz >= 2 * fps) return VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.phys, surf, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.phys, surf, &n, modes.data());
    VkPresentModeKHR best = VK_PRESENT_MODE_FIFO_KHR;
    for (VkPresentModeKHR m : modes) if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) best = m;
    for (VkPresentModeKHR m : modes) if (m == VK_PRESENT_MODE_MAILBOX_KHR) best = m;
    return best;
}

static void destroy_chain(Gpu& g, Swap& s)
{
    vkDeviceWaitIdle(g.device);
    if (s.pool) vkDestroyCommandPool(g.device, s.pool, nullptr);
    if (s.chain) vkDestroySwapchainKHR(g.device, s.chain, nullptr);
    s.pool = VK_NULL_HANDLE; s.chain = VK_NULL_HANDLE;
    s.images.clear(); s.blits.clear();
}

static bool make_chain(Gpu& g, Swap& s, const Image& out)
{
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.phys, s.surface, &caps);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return false;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, s.surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, s.surface, &n, fmts.data());
    s.format = fmts[0].format;
    VkColorSpaceKHR space = fmts[0].colorSpace;
    for (auto& f : fmts)   // the frame is stored as written (UNORM), shown as such
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) { s.format = f.format; space = f.colorSpace; break; }
    s.extent = caps.currentExtent;
    if (!s.extent.width || !s.extent.height) return false;   // a minimised window
    VkSwapchainCreateInfoKHR ci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    ci.surface = s.surface;
    // Two images where the surface allows it (fewer is the driver's
    // memory: about 34 MB of VRAM and 9 MB of private bytes a third image
    // cost on a GTX 1660 Ti, 11-28; FURY_MEM_LOG).
    ci.minImageCount = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = s.format; ci.imageColorSpace = space; ci.imageExtent = s.extent;
    ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    // Read back by the preview's shots, and the wallpaper's under FURY_SHOT_SCRIPT (tests) only.
    s.readable = (s.letterbox || (!g_preview && getenv("FURY_SHOT_SCRIPT"))) && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (s.readable) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = s.mode;   // pick_present_mode
    ci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(g.device, &ci, nullptr, &s.chain) != VK_SUCCESS) return false;
    vkGetSwapchainImagesKHR(g.device, s.chain, &n, nullptr);
    s.images.resize(n);
    vkGetSwapchainImagesKHR(g.device, s.chain, &n, s.images.data());
    if (FILE* f = fury_mem_log()) {   // the driver's images: their size is not queryable, w * h * 4 each
        fprintf(f, "swapchain: %u images %ux%u format %d present mode %d: about %.1f MB (driver-owned, not in the player's list)\n", n,
                s.extent.width, s.extent.height, (int)s.format, (int)s.mode, n * 4.0 * s.extent.width * s.extent.height / 1048576.0);
        fury_mem_stage("furia-lwp: swapchain made");
    }

    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.queueFamilyIndex = g.family;
    vkCreateCommandPool(g.device, &pci, nullptr, &s.pool);
    s.blits.resize(n);
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = s.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = n;
    vkAllocateCommandBuffers(g.device, &cai, s.blits.data());
    for (uint32_t i = 0; i < n; i++) {
        VkCommandBuffer c = s.blits[i];
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(c, &bi);
        VkImageMemoryBarrier sb{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        sb.srcQueueFamilyIndex = sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        sb.image = s.images[i];
        sb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        sb.srcAccessMask = 0; sb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &sb);
        // Player leaves output in SHADER_READ_ONLY_OPTIMAL; transition to TRANSFER_SRC_OPTIMAL for blit.
        VkImageMemoryBarrier ob{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        ob.srcQueueFamilyIndex = ob.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ob.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, out.base_mip, 1, 0, 1 };
        ob.image = out.img;
        ob.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; ob.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ob.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        ob.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(c,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ob);
        // Stretched to the window; at the window's own size (1080p on a
        // 1920x1080 monitor) pixel for pixel: NEAREST over equal extents.
        VkImageBlit r{};
        r.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, out.base_mip, 0, 1 };
        r.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        r.srcOffsets[1] = { (int32_t)out.w, (int32_t)out.h, 1 };
        r.dstOffsets[1] = { (int32_t)s.extent.width, (int32_t)s.extent.height, 1 };
        bool same = out.w == s.extent.width && out.h == s.extent.height;
        if (s.letterbox) {
            // The preview: the largest rectangle of the frame's aspect (16:9)
            // inside the client, centred; the bars cleared to black first.
            const int64_t W = s.extent.width, H = s.extent.height;
            int64_t w = W, h = W * out.h / out.w;
            if (h > H) { h = H; w = H * out.w / out.h; }
            if (w < 1) w = 1;
            if (h < 1) h = 1;
            r.dstOffsets[0] = { (int32_t)((W - w) / 2), (int32_t)((H - h) / 2), 0 };
            r.dstOffsets[1] = { (int32_t)((W - w) / 2 + w), (int32_t)((H - h) / 2 + h), 1 };
            s.dst0 = r.dstOffsets[0]; s.dst1 = r.dstOffsets[1];
            same = w == (int64_t)out.w && h == (int64_t)out.h;
            const VkClearColorValue black{};
            const VkImageSubresourceRange all{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(c, s.images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
            VkMemoryBarrier cb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };   // the clear, then the blit over it
            cb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; cb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cb, 0, nullptr, 0, nullptr);
        }
        vkCmdBlitImage(c, out.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &r, same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        sb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; sb.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        sb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; sb.dstAccessMask = 0;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &sb);
        ob.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; ob.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ob.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; ob.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &ob);
        vkEndCommandBuffer(c);
    }
    return true;
}

// The preview's shot: swapchain image `img` as the blit left it (its frame
// done: the caller waited for the fence; not yet presented), whole, to a PNG.
static bool swap_shot(Gpu& g, Swap& s, uint32_t img, const std::wstring& png, std::string& err)
{
    if (!s.readable) { err = "the swapchain images cannot be read (no TRANSFER_SRC)"; return false; }
    const uint32_t w = s.extent.width, h = s.extent.height;
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = (VkDeviceSize)w * h * 4; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(g.device, &bi, nullptr, &buf) != VK_SUCCESS) { err = "buffer"; return false; }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g.device, buf, &mr);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = g.memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(g.device, &ai, nullptr, &mem) != VK_SUCCESS) { vkDestroyBuffer(g.device, buf, nullptr); err = "memory"; return false; }
    vkBindBufferMemory(g.device, buf, mem, 0);
    g.begin();
    VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    b.image = s.images[img];
    b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(g.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy c{};
    c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.imageExtent = { w, h, 1 };
    vkCmdCopyImageToBuffer(g.cmd, s.images[img], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = 0;
    vkCmdPipelineBarrier(g.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    g.submit_wait();
    void* p = nullptr;
    vkMapMemory(g.device, mem, 0, bi.size, 0, &p);
    std::vector<uint8_t> px((const uint8_t*)p, (const uint8_t*)p + bi.size);
    vkUnmapMemory(g.device, mem);
    vkFreeMemory(g.device, mem, nullptr);
    vkDestroyBuffer(g.device, buf, nullptr);
    if (s.format == VK_FORMAT_R8G8B8A8_UNORM)
        for (size_t i = 0; i < px.size(); i += 4) std::swap(px[i], px[i + 2]);
    if (!settings_write_png(png, (int)w, (int)h, px.data())) { err = "cannot write the PNG"; return false; }
    return true;
}

// ---- data -------------------------------------------------------------------

// Default data, found from the exe's folder or the one above it (build/), not
// from the working directory, so a double-click works:
//   720p:  GAME_DERIVED_do_not_share/fx/modes_fx.frame.* (static_fx with draw
//          1's programs of the other effect modes, tools/rec_splice.py
//          variants: every path kind), else fx/static_fx.frame.* (the spliced
//          record, tools/rec_splice.py alts: pin/static with the chain and the
//          opcode families' draws, fury_scene.h), else pin/static.frame.* (the
//          port's pinned static-shot capture; draws 1-25 are the background,
//          the rest the menu);
//   1080p: fx/modes_fx1080.frame.* (modes_1080 spliced as modes_fx: the 1080p
//          chain and alternatives of the fx1080/op<XX> captures), else
//          fx/modes_1080.frame.* (pin1080/static with the programs of the
//          1080p captures of modes 9, 10, 11, 5; no glitch), else
//          pin1080/static.frame.* (the reference's pinned 1080p capture;
//          static paths only);
// and extracted/fury.envsettings. Or: furia-lwp <frame.rec> <frame.spv>
// <fury.envsettings>, which plays that record whatever the resolution item
// says (then greyed). A record with more draws than the 51-draw frame is taken
// as spliced (FuryScene::prepare with fx); only then can the tray's "Glitch
// effect" draw the sub-effect.
// Testing override for 720p, read once at start: FURY_FX=0 plays pin/static
// even when the spliced record is there; FURY_FX=<path> plays that spliced
// .rec and the .spv beside it (1 or unset: the default).
struct Data { std::string rec, spv; };

static bool exists(const std::string& f) { return GetFileAttributesA(f.c_str()) != INVALID_FILE_ATTRIBUTES; }

static bool find_record(const std::string& base, int res, const char* fx_env, Data& d)
{
    const std::string g = base + "/GAME_DERIVED_do_not_share/";
    auto pick = [&](const std::string& stem) {
        if (!exists(stem + ".frame.rec") || !exists(stem + ".frame.spv")) return false;
        d = { stem + ".frame.rec", stem + ".frame.spv" };
        return true;
    };
    // With OnEnable's start effect (its draws after draw 25: fx/modes_fx_start,
    // modes_fx1080_start) first, then the records without it.
    if (res == 1080)
        return pick(g + "fx/modes_fx1080_start") || pick(g + "fx/modes_fx1080") || pick(g + "fx/modes_1080") ||
               pick(g + "pin1080/static");
    if (!exists(g + "pin/static.frame.rec")) return false;
    if (fx_env && *fx_env && strcmp(fx_env, "0") && strcmp(fx_env, "1")) {
        const std::string r = fx_env;
        d = { r, r.size() > 4 && r.compare(r.size() - 4, 4, ".rec") == 0 ? r.substr(0, r.size() - 4) + ".spv" : r + ".spv" };
        return true;
    }
    if (!(fx_env && !strcmp(fx_env, "0")) &&
        (pick(g + "fx/modes_fx_start") || pick(g + "fx/modes_fx") || pick(g + "fx/static_fx")))
        return true;
    return pick(g + "pin/static");
}

// ---- one record playing -----------------------------------------------------

struct Desk {
    HINSTANCE inst; HWND wnd; RECT mon; int hz;
    VkSurfaceKHR surface;
    LARGE_INTEGER t0;          // the menu theme's clock, kept across a resolution change
    LoopbackBands* music;
    FuryMenuTheme* theme;      // loaded or not (g_has_theme)
    // The game's timer (FuryGameClock): its T is the band's clock, its frame
    // dt the sound update's (the normaliser's); kept across a resolution
    // change. last_tick: the counter at its last update (0: none yet).
    FuryGameClock clock;
    LARGE_INTEGER last_tick;
};

// The resolution item asks for another record or output size than the one playing.
static bool res_changed(uint32_t playing_w, uint32_t playing_h, bool playing_1080)
{
    uint32_t rw = 0, rh = 0; bool hd = false;
    resolve_win_resolution(g_settings.res, g_mon_w, g_mon_h, g_discrete_gpu, g_has_1080, g_preview && (!g_saver || g_saver_parent), rw, rh, hd);
    return rw != playing_w || rh != playing_h || hd != playing_1080;
}

// FURY_LOG=<file>: one line per live change of the settings (what, how, how long).
static void live_log(const char* fmt, ...)
{
    static FILE* f = nullptr;
    static bool tried = false;
    // The preview logs to FURY_PREVIEW_LOG: it inherits the environment of
    // the process that started it, whose FURY_LOG it must not write.
    if (!tried) { tried = true; if (const char* p = getenv(g_preview ? "FURY_PREVIEW_LOG" : "FURY_LOG")) f = fopen(p, "a"); }
    static char b[16384];   // this (the render) thread only
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    OutputDebugStringA(b);
    if (f) { fputs(b, f); fflush(f); }
}

// ---- the model set ----------------------------------------------------------

// Files to load and their names (UTF-8, the entry's path without .points2:
// "Fury/qirex_c1"), and where they came from.
struct ModelSet {
    std::vector<std::wstring> files;
    std::vector<std::string> names;
    const char* how = "";
};

// The files the selection gives under the model root; none: the default's
// (Fury); none either: the 19 ships of the folder read before models/ (no
// models/Fury, so nothing breaks).
static ModelSet legacy_set()
{
    ModelSet m;
    // None there (data/ without the private folder): no set.
    if (g_legacy_points2.empty() || GetFileAttributesW(fury_wide(g_legacy_points2 + "/" + kFuryCloudNames[0] + ".points2").c_str()) ==
                                        INVALID_FILE_ATTRIBUTES)
        return m;
    for (int i = 0; i < 19; i++) {
        m.files.push_back(fury_wide(g_legacy_points2 + "/" + kFuryCloudNames[i] + ".points2"));
        m.names.push_back(std::string("Fury/") + kFuryCloudNames[i]);
    }
    m.how = "no models/Fury: the 19 ships of the extracted folder";
    return m;
}

static ModelSet model_set(const std::vector<std::wstring>& sel)
{
    ModelSet m;
    if (!g_model_root.empty()) {
        m.files = fury_models_resolve(g_model_root, sel, &m.names);
        m.how = "as chosen";
        if (m.files.empty()) {
            m.names.clear();
            m.files = fury_models_resolve(g_model_root, fury_models_default(), &m.names);
            m.how = "the chosen give none: the default, Fury";
        }
        if (m.files.empty()) {
            m.names.clear();
            m.files = fury_models_resolve(g_model_root, { L"Examples" }, &m.names);
            m.how = "no ship models available: bundled examples";
        }
    }
    return m.files.empty() ? legacy_set() : m;
}

// The set as loaded: the scene's models (those left out are logged by load_set).
static void log_set(const char* what, const ModelSet& m, const FuryScene& scene)
{
    std::string list;
    for (int i = 0; i < scene.clouds(); i++) list += (i ? ", " : "") + std::string(scene.cloud_name(i));
    live_log("furia-lwp: %s: %d of %zu loaded (%s): %s\n", what, scene.clouds(), m.files.size(), m.how, list.c_str());
}

// The set into a scene (FuryScene::load_models); a file that is no .points2
// is left out with a log line. When none loads, the default's, then the old
// folder's. `m` ends as the set loaded.
static bool load_set(Player& player, FuryScene& scene, ModelSet& m, std::string& err)
{
    std::vector<ModelSet> tries{ m };
    ModelSet d = model_set(fury_models_default()), l = legacy_set();
    d.how = "none of the chosen loads: the default";
    if (d.files != m.files) tries.push_back(d);
    if (l.files != m.files && l.files != d.files) tries.push_back(l);
    for (const ModelSet& t : tries) {
        if (t.files.empty()) continue;
        std::string skipped;
        const bool ok = scene.load_models(player, t.files, t.names, skipped, err);
        if (!skipped.empty()) live_log("furia-lwp: models left out:\n%s", skipped.c_str());
        if (ok) { m = t; return true; }
    }
    if (err.empty()) err = "no models";
    return false;
}

// No model to play (a fresh clone, nothing extracted or converted; or Fury
// missing and nothing else checked): the desktop window black, the settings
// window opened once with the hint; an Apply that gives models ends the wait
// (true: the caller prepares the record). Exit too.
// The model root: models/ beside the exe or one folder up (build/), as the
// data; the one holding Fury/ first; empty if neither exists.
static std::wstring find_model_root()
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir = dir.substr(0, dir.find_last_of(L"\\/"));
    std::wstring any;
    for (const std::wstring& b : { dir, dir + L"\\.." }) {
        wchar_t full[MAX_PATH];
        if (!GetFullPathNameW((b + L"\\models").c_str(), MAX_PATH, full, nullptr)) continue;
        const DWORD a = GetFileAttributesW(full), f = GetFileAttributesW((std::wstring(full) + L"\\Fury").c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (f != INVALID_FILE_ATTRIBUTES && (f & FILE_ATTRIBUTE_DIRECTORY)) return full;
        if (any.empty()) any = full;
    }
    return any;
}

static bool wait_for_models(Desk& k)
{
    static bool opened = false;
    g_no_models = true;
    live_log("furia-lwp: no models (root %s): waiting for a selection\n", fury_utf8(g_model_root).c_str());
    if (!opened) { opened = true; g_open_settings = false; settings_open(settings_host()); }
    g_playing = true;   // the test hooks' "a record plays": the window is up
    ULONGLONG painted = 0;
    while (!g_quit) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) g_quit = true;
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        if (take_request()) {
            // models/ may have appeared (extracted, converted) since the start;
            // the root is read on the settings window's thread only at its opening.
            if (g_model_root.empty() || GetFileAttributesW((g_model_root + L"\\Fury").c_str()) == INVALID_FILE_ATTRIBUTES)
                g_model_root = find_model_root();
            EnterCriticalSection(&g_lock);
            const ModelSet want = model_set(g_settings.models);
            LeaveCriticalSection(&g_lock);
            if (!want.files.empty()) {
                live_log("furia-lwp: models applied: %zu files (%s): playing\n", want.files.size(), want.how);
                // The window's Apply could not know (nothing to check in an
                // empty tree: "No model checked"): play() says what loaded.
                g_status_on_load = true;
                break;
            }
            live_log("furia-lwp: settings applied, still no models\n");
            settings_set_status(kNoModelsHint);
        }
        if (GetTickCount64() - painted > 1000) {   // black, kept black (no swap chain here)
            painted = GetTickCount64();
            if (HDC dc = GetDC(k.wnd)) {
                RECT r; GetClientRect(k.wnd, &r);
                FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
                ReleaseDC(k.wnd, dc);
            }
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
    }
    g_no_models = false;
    return true;
}

// Plays `d` until Exit or a change of the resolution (true; g_quit tells
// which); false with err when the record cannot be prepared or shown.
// Everything it makes (player, targets, swap chain) is gone when it returns.
// The settings window's Apply reaches it between frames (take_request): the
// effects in place (FuryScene::update_effects) or, for a shape key, by a new
// player and scene that take over the old ones' state (rebuild); a failed
// rebuild returns true, and the caller prepares the record anew.
static bool play(Gpu& g, Desk& k, const Data& d, const FuryEnv& env, bool args,
                 uint32_t render_w, uint32_t render_h, bool use_1080, std::string& err)
{
    std::unique_ptr<Player> player(new Player(g));
    std::unique_ptr<FuryScene> scene(new FuryScene);
    LARGE_INTEGER seed;
    QueryPerformanceCounter(&seed);   // the game seeds rand() from the clock too
    // Paths of every kind (PickPath's own roll) when the record has draw 1's
    // program for each mode they reach (modes_fx, modes_1080); static paths
    // only otherwise (static_fx, pin/static, pin1080/static).
    EnterCriticalSection(&g_lock);
    scene->set_effects(g_settings.fx);   // [effects]
    // The model set ([models]): its every model equally likely, all resident.
    ModelSet models = model_set(g_settings.models);
    LeaveCriticalSection(&g_lock);
    if (g_preview && !g_saver) {   // the one file, no fallback: a reject is the preview's answer
        models = ModelSet();
        models.files = { g_preview_file };
        const size_t sl = g_preview_file.find_last_of(L"\\/");
        std::wstring n = sl == std::wstring::npos ? g_preview_file : g_preview_file.substr(sl + 1);
        if (n.size() > 8 && !_wcsicmp(n.c_str() + n.size() - 8, L".points2")) n.resize(n.size() - 8);
        models.names = { fury_utf8(n) };
        models.how = "the preview's file";
    }
    if (models.files.empty() && g_saver) { err = "No models: run install-windows.ps1 or add models/Fury/*.points2 beside the screensaver."; return false; }
    if (!g_preview && models.files.empty()) return wait_for_models(k);
    if (!player->load(d.rec, d.spv, err, kLiveRing)) return false;
    if (!args && use_1080 && render_w && render_h && (render_w != 1920 || render_h != 1080))
        player->set_render_scale(render_w, render_h);
    if (g_preview && !g_saver) {
        std::string skipped;
        if (!scene->load_models(*player, models.files, models.names, skipped, err)) {
            err = skipped.empty() ? err : skipped;
            g_preview_bad = true;
            return false;
        }
    } else if (!load_set(*player, *scene, models, err)) return false;
    fury_mem_stage("furia-lwp: models read (host clouds)");
    if (!scene->prepare(*player, player->draws() > FuryScene::kBaseDraws, err)) return false;
    fury_mem_stage("furia-lwp: scene prepared (clouds freed)");
    player->mem_report("furia-lwp: play");
    log_set("models", models, *scene);
    if (g_status_on_load) {
        g_status_on_load = false;
        const int n = scene->clouds();
        settings_set_status(L"Models loaded: " + std::to_wstring(n) + (n == 1 ? L" model, playing." : L" models, playing."));
    }
    // Whether the bloom history (Photo Mode's motion blur, weighed 0) is left
    // out, or why not (FuryScene::history_note): to the debugger's output.
    OutputDebugStringA(("furia-lwp: " + scene->history_note() + "\n").c_str());
    const int kind = scene->can_play(env, 0) ? 0 : 3;
    scene->set_kind(kind);
    // OnEnable's start effect is drawn whenever the record has it, whatever
    // the glitch item says (the user, 11-27); that item is the backdrop's own
    // scripts only. [effects] start_effect=0: not drawn (the logic steps it).
    scene->draw_start_fx(g_settings.fx.start_effect);
    // [models] hold_seconds, before start (it holds the first model too); a
    // preview has one model: nothing to hold.
    scene->logic().set_hold(g_preview && !g_saver ? 0.0f : g_settings.hold);
    // [models] morph_wait_seconds, before start (it counts from the first
    // frame); the preview too: its shots are the wallpaper's.
    scene->logic().set_morph_wait(g_settings.morph_wait);
    if (!scene->start(*player, env, (uint32_t)seed.QuadPart, err)) return false;
    fury_mem_stage("furia-lwp: scene started");
    if (!g_preview) live_log("furia-lwp: hold %g s\n", (double)g_settings.hold);
    live_log("%s: morph wait %g s\n", g_preview ? "preview" : "furia-lwp", (double)g_settings.morph_wait);
    live_log("%s: colours %s\n", g_preview ? "preview" : "furia-lwp", g_settings.fx.colours.spec().c_str());
    g_has_fx = scene->has_fx();
    g_res = player->output() ? (int)player->output()->h : scene->height();
    if (!g_preview && player->output())
        live_log("furia-lwp: playing %ux%u (setting=%d, monitor %ux%u, %s GPU)\n",
                 player->output()->w, player->output()->h, g_settings.res, g_mon_w, g_mon_h,
                 g_discrete_gpu ? "discrete" : "integrated");
    if (g_open_settings) { g_open_settings = false; settings_open(settings_host()); }
    g_playing = true;
    Swap s;
    s.surface = k.surface;
    s.letterbox = g_preview && !g_saver;
    s.mode = pick_present_mode(g, s.surface, g_settings.fps, k.hz);
    fury_mem_stage("furia-lwp: before the swapchain");
    // A preview started minimised has no chain until it is restored.
    if (!make_chain(g, s, *player->output()) && !(g_preview && IsIconic(k.wnd))) {
        err = g_preview ? "cannot present to the preview window" : "cannot present to the desktop window";
        return false;
    }
    if (g_preview)
        live_log("preview: playing %s at %dp, client %ux%u, frame at (%d,%d)-(%d,%d), present mode %d\n", models.names[0].c_str(),
                 scene->height(), s.extent.width, s.extent.height, s.dst0.x, s.dst0.y, s.dst1.x, s.dst1.y, (int)s.mode);
    // FURY_PREVIEW_SCRIPT (tests, the preview only): "t<seconds>:<verb>[:<arg>]"
    // tokens, run in order once that many seconds have passed since play
    // began: shot:<png> (the next presented image, read back from the
    // swapchain, the whole client area), size:<w>x<h> (the client area, in
    // pixels), min, restore, close. FURY_SHOT_SCRIPT, the same for the
    // wallpaper: shot only (the image the desktop window gets).
    struct Step { double t; std::string verb, arg; };
    std::vector<Step> script;
    if (const char* e = getenv(g_preview ? "FURY_PREVIEW_SCRIPT" : "FURY_SHOT_SCRIPT")) {
        std::string all = e;
        size_t at = 0;
        while (at < all.size()) {
            size_t end = all.find(' ', at);
            const std::string tok = all.substr(at, end == std::string::npos ? std::string::npos : end - at);
            at = end == std::string::npos ? all.size() : end + 1;
            const size_t c1 = tok.find(':');
            if (tok.size() < 2 || tok[0] != 't' || c1 == std::string::npos) continue;
            const size_t c2 = tok.find(':', c1 + 1);
            script.push_back({ atof(tok.c_str() + 1), tok.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1),
                               c2 == std::string::npos ? "" : tok.substr(c2 + 1) });
        }
    }
    size_t script_at = 0;
    std::string shot_path;
    long long drawn = 0;
    const auto play_t0 = std::chrono::steady_clock::now();
    VkSemaphoreCreateInfo semi{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    vkCreateSemaphore(g.device, &semi, nullptr, &s.acquired);
    vkCreateSemaphore(g.device, &semi, nullptr, &s.done);
    VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(g.device, &fi, nullptr, &s.fence);

    // A shape key changed (FuryScene::shape_differs): the record prepared
    // again with g_settings.fx beside the playing one, which hands over its
    // logic and exposure (FuryScene::adopt) and its targets' contents
    // (Player::adopt_targets); then the old ones go. No frame in flight.
    // A new model set comes the same way: the new scene's logic takes the
    // old one's state with the new table (FuryScene::adopt).
    auto rebuild = [&](std::string& why, ModelSet& set) -> bool {
        std::unique_ptr<Player> np(new Player(g));
        std::unique_ptr<FuryScene> ns(new FuryScene);
        ns->set_effects(g_settings.fx);
        fury_mem_stage("furia-lwp: rebuild (Apply)");
        if (!np->load(d.rec, d.spv, why, kLiveRing)) return false;
        if (!args && use_1080 && render_w && render_h && (render_w != 1920 || render_h != 1080))
            np->set_render_scale(render_w, render_h);
        if (!load_set(*np, *ns, set, why) || !ns->prepare(*np, np->draws() > FuryScene::kBaseDraws, why))
            return false;
        np->mem_report("furia-lwp: rebuild (Apply)");
        ns->set_kind(kind);
        if (!ns->start(*np, env, (uint32_t)seed.QuadPart, why)) return false;
        ns->adopt(*scene);
        ns->draw_start_fx(g_settings.fx.start_effect);
        if (!np->adopt_targets(*player, why)) return false;
        destroy_chain(g, s);   // its blits read the old output
        scene = std::move(ns);
        player = std::move(np);
        return make_chain(g, s, *player->output()) || (why = "cannot present to the desktop window", false);
    };

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER freq, next, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&next);
    ULONGLONG checked = 0;
    int chain_fps = g_settings.fps;
    bool paused = false, rebuild_failed = false;
    const uint32_t playing_w = render_w, playing_h = render_h;
    const bool playing_1080 = use_1080;
    while (!g_quit) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) g_quit = true;
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        // The settings window's Apply, between frames.
        if (take_request() && !(!args && res_changed(playing_w, playing_h, playing_1080))) {
            vkWaitForFences(g.device, 1, &s.fence, VK_TRUE, UINT64_MAX);
            const auto t0 = std::chrono::steady_clock::now();
            // The model set: rebuilt when the files it gives changed (a
            // folder's new files included); the scan is the root's, ~ms.
            ModelSet want = model_set(g_settings.models);
            const bool new_models = want.files != models.files;
            const bool shape = FuryScene::shape_differs(g_settings.fx, scene->effects()) || new_models;
            const bool new_colours = g_settings.fx.colours != scene->effects().colours;
            std::string why;
            if (!shape) scene->update_effects(g_settings.fx);
            else if (!rebuild(why, want)) { rebuild_failed = true; err = why; }
            else if (new_models) models = want;
            if (shape) fury_mem_stage("furia-lwp: rebuilt, the old player and scene freed");
            scene->draw_start_fx(g_settings.fx.start_effect);
            live_log("furia-lwp: settings applied %s (%.1f ms)%s%s\n",
                     shape ? (rebuild_failed ? "by a new scene: FAILED, preparing anew" : "by a new player and scene")
                           : "in place",
                     1e3 * std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                     why.empty() ? "" : ": ", why.c_str());
            if (new_models && !rebuild_failed) {
                log_set("models applied", models, *scene);
                live_log("furia-lwp: showing %s, next %s\n", scene->cloud_name(scene->logic().cloud()),
                         scene->cloud_name(scene->logic().next_cloud()));
            }
            if (rebuild_failed) break;
            if (new_colours) {   // in place either way (FuryScene::update_effects, or the new scene's set_effects)
                const float* pc = scene->logic().particle_colour();
                const float* rc = scene->logic().ramp_colour();
                live_log("furia-lwp: colours applied: %s (particle %.9g %.9g %.9g, ramp %.9g %.9g %.9g)\n",
                         g_settings.fx.colours.spec().c_str(), pc[0], pc[1], pc[2], rc[0], rc[1], rc[2]);
            }
            // The hold: in place, from the next cloud change on.
            if (scene->logic().hold() != g_settings.hold) {
                scene->logic().set_hold(g_settings.hold);
                live_log("furia-lwp: hold applied in place: %g s (model %s current since %.2f s, clock %.2f s)\n",
                         (double)g_settings.hold, scene->cloud_name(scene->logic().cloud()), scene->logic().current_since(),
                         scene->logic().hold_clock());
            }
            // The morph wait: in place, from the next path change on.
            if (scene->logic().morph_wait() != g_settings.morph_wait) {
                scene->logic().set_morph_wait(g_settings.morph_wait);
                live_log("furia-lwp: morph wait applied in place: %g s (last morph shot ended at %.2f s, clock %.2f s)\n",
                         (double)g_settings.morph_wait, scene->logic().morph_end(), scene->logic().hold_clock());
            }
        }
        if (g_quit || (!args && res_changed(playing_w, playing_h, playing_1080))) break;
        if (!g_preview) {
            // FURY_SHOT_SCRIPT's shots that are due (drawn frames only: a paused
            // wallpaper takes them when it draws again).
            const double since = std::chrono::duration<double>(std::chrono::steady_clock::now() - play_t0).count();
            while (shot_path.empty() && script_at < script.size() && script[script_at].t <= since) {
                const Step& st = script[script_at++];
                if (st.verb == "shot") shot_path = st.arg;
            }
        }
        if (g_preview) {
            // FURY_PREVIEW_SCRIPT's steps that are due.
            if (g_saver_parent && GetTickCount64() - checked >= 250) {
                checked = GetTickCount64();
                if (!IsWindow(g_saver_parent) || !IsWindow(k.wnd)) { g_quit = true; break; }
                RECT rect{}; GetClientRect(g_saver_parent, &rect);
                SetWindowPos(k.wnd, nullptr, 0, 0, rect.right, rect.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            const double since = std::chrono::duration<double>(std::chrono::steady_clock::now() - play_t0).count();
            while (script_at < script.size() && script[script_at].t <= since) {
                const Step& st = script[script_at++];
                if (st.verb == "shot") shot_path = st.arg;
                else if (st.verb == "min") ShowWindow(k.wnd, SW_MINIMIZE);
                else if (st.verb == "restore") ShowWindow(k.wnd, SW_RESTORE);
                else if (st.verb == "close") PostMessageW(k.wnd, WM_CLOSE, 0, 0);
                else if (st.verb == "size") {
                    const int cw = atoi(st.arg.c_str()), ch = atoi(st.arg.c_str() + st.arg.find('x') + 1);
                    RECT r{ 0, 0, cw, ch };
                    AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongPtrW(k.wnd, GWL_STYLE), FALSE,
                                             (DWORD)GetWindowLongPtrW(k.wnd, GWL_EXSTYLE), GetDpiForWindow(k.wnd));
                    SetWindowPos(k.wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
                }
                live_log("preview: t %.2f s, frame %lld: script %s%s%s\n", since, drawn, st.verb.c_str(), st.arg.empty() ? "" : " ",
                         st.arg.c_str());
            }
            // Minimised: nothing drawn (the desktop's pause rules are the wallpaper's).
            const bool was = paused;
            paused = IsIconic(k.wnd) != FALSE;
            if (paused != was) live_log("preview: %s at frame %lld\n", paused ? "minimised, paused" : "restored, drawing", drawn);
        } else if (GetTickCount64() - checked >= 250) {
            checked = GetTickCount64();
            if (shell_check(k.wnd)) break;
            attach_check(k.wnd);
            const bool fs = g_settings.pause_fullscreen && app_fullscreen();
            const bool cv = !fs && g_settings.pause_covered && desktop_covered(k.mon);
            if ((fs || cv) != paused) {   // logged on a change only
                const char* why = fs ? "an app is fullscreen" : cv ? "the desktop is covered" : "the desktop shows";
                live_log("furia-lwp: %s at frame %lld: %s\n", paused ? "drawing" : "paused", drawn, why);
                static int changes = 0;
                if (++changes <= 20) alog("%s at frame %lld: %s\n", paused ? "drawing" : "paused", drawn, why);
            }
            paused = fs || cv;
        }
        if (paused) {   // nothing to draw: sleep until a message or the next check
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 250, QS_ALLINPUT);
            QueryPerformanceCounter(&next);
            continue;   // the timer's next dt is above 0.5 s: 1/60, as the game's
        }
        // One frame every 1/fps s.
        const LONGLONG period = freq.QuadPart / g_settings.fps;
        next.QuadPart += period;
        QueryPerformanceCounter(&now);
        if (next.QuadPart < now.QuadPart - period) next = now;   // fell behind: do not catch up
        if (next.QuadPart > now.QuadPart) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((next.QuadPart - now.QuadPart) * 10000000 / freq.QuadPart);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            HANDLE hs[1] = { timer };
            MsgWaitForMultipleObjects(1, hs, FALSE, INFINITE, QS_ALLINPUT);
            QueryPerformanceCounter(&now);
            if (now.QuadPart < next.QuadPart) { next.QuadPart -= period; continue; }   // a message woke us
        }

        vkWaitForFences(g.device, 1, &s.fence, VK_TRUE, UINT64_MAX);
        if (g_settings.fps != chain_fps) {   // the fps setting changed: maybe another present mode
            chain_fps = g_settings.fps;
            const VkPresentModeKHR pm = pick_present_mode(g, s.surface, chain_fps, k.hz);
            if (pm != s.mode) { destroy_chain(g, s); s.mode = pm; make_chain(g, s, *player->output()); }
        }
        if (g_preview) {
            // The client area resized (or restored): a chain of its size.
            RECT cr{};
            GetClientRect(k.wnd, &cr);
            if (!s.chain || (UINT)cr.right != s.extent.width || (UINT)cr.bottom != s.extent.height) {
                destroy_chain(g, s);
                const bool made = make_chain(g, s, *player->output());
                live_log("preview: frame %lld: client %ldx%ld: swapchain %s, frame at (%d,%d)-(%d,%d)\n", drawn, cr.right, cr.bottom,
                         made ? "made" : "NOT MADE", s.dst0.x, s.dst0.y, s.dst1.x, s.dst1.y);
                if (!made) { MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT); continue; }
            }
        }
        if (!s.chain && !g_preview) {   // not remade (below): the window died with the shell, or try again
            if (shell_check(k.wnd)) break;
            if (!make_chain(g, s, *player->output())) { MsgWaitForMultipleObjects(0, nullptr, FALSE, 250, QS_ALLINPUT); continue; }
        }
        uint32_t img = 0;
        LARGE_INTEGER acq0; QueryPerformanceCounter(&acq0);
        VkResult r = vkAcquireNextImageKHR(g.device, s.chain, UINT64_MAX, s.acquired, VK_NULL_HANDLE, &img);
        LARGE_INTEGER acq1; QueryPerformanceCounter(&acq1);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && !g_preview) {
            alog("acquire result %d at frame %lld\n", (int)r, drawn);
            if (shell_check(k.wnd)) break;
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            if (g_preview) live_log("preview: frame %lld: acquire out of date, chain made anew\n", drawn);
            destroy_chain(g, s); make_chain(g, s, *player->output()); continue;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && g_preview) {
            live_log("preview: frame %lld: acquire error %d\n", drawn, (int)r);
            destroy_chain(g, s);
            continue;
        }
        // The game's frame: nothing is in flight now (the fence), so the
        // per-frame data can be rewritten in place.
        scene->logic().set_fps(chain_fps);
        // The sound system's bands for this frame (the widget reads them in
        // the next frame's update, as the game's does).
        LoopbackBands& music = *k.music;
        // [effects] music=0: no music reaction at all, the pin (as source=none),
        // whatever the source item says; PC audio is then not captured.
        const bool react = g_settings.fx.music;
        if ((react && g_settings.music == kMusicPc) != music.running()) {
            if (!react || g_settings.music != kMusicPc) music.stop();
            else if (!music.start()) {   // no output device
                EnterCriticalSection(&g_lock);
                g_settings.music = g_has_theme ? kMusicMenu : kMusicNone;
                LeaveCriticalSection(&g_lock);
            }
        }
        // The game's timer, once a frame (0x45610C), and the main loop's dt
        // (0x11C30): the band's clock and the sound update's dt.
        if (k.last_tick.QuadPart) k.clock.tick(now.QuadPart - k.last_tick.QuadPart, (double)freq.QuadPart);
        else k.clock.tick_dt(1.0f / 60.0f);
        k.last_tick = now;
        float bands[16];
        if (react && g_settings.music == kMusicMenu && g_has_theme) {
            // The block at the time since start, through the normaliser with
            // this frame's dt: the sound system's update (0x307AA4, slot 3 of
            // the task tree 0x2B2898) gets the main loop's frame dt, as every
            // updatable does; the recordings agree (the normaliser's dt within
            // the widget clock's increment on every frame judged). Which block
            // a frame takes depends on when its sound update runs; here: at
            // the frame's start time.
            k.theme->bands((double)(now.QuadPart - k.t0.QuadPart) / (double)freq.QuadPart, k.clock.frame_dt(), bands);
            scene->logic().set_bands(bands);
        }
        else if (music.running()) { music.set_response(g_settings.pc_response); music.bands(k.clock.frame_dt(), bands); scene->logic().set_bands(bands); }
        else scene->logic().set_bands(nullptr);
        scene->show_fx(g_settings.glitch);
        // The widget's update gets the main loop's frame dt too (0x11CB8 ->
        // the task tree 0x2B2898 -> slot 3, 0xA39EC -> 0xA35B0).
        scene->frame(k.clock.t(), k.clock.frame_dt());
        // FURY_TRACE=<file>: one line per drawn frame (time since start, the
        // time since the last drawn frame, the theme's row, pulse, exposure
        // fc3 and luma, m (g+0x1770), the glow's byte, the wave's pivot), for
        // comparing the live wallpaper with the recordings.
        {
            static FILE* trace = nullptr;
            static bool tried = false;
            static LONGLONG last = 0;
            if (!tried) {
                tried = true;
                if (const char* p = getenv(g_preview ? "FURY_PREVIEW_TRACE" : "FURY_TRACE")) {
                    trace = fopen(p, "w");
                    if (trace) fprintf(trace, "t dt row pulse fc3 luma m glow pivot_x pivot_y"
                                              " kind path mode frame frames cloud next brightness fx_op fx_draws adapted"
                                              " colour_r colour_g colour_b\n");
                }
            }
            if (trace) {
                const double t = (double)(now.QuadPart - k.t0.QuadPart) / (double)freq.QuadPart;
                const FuryBackdrop& L = scene->logic();
                const float* pcol = L.particle_colour();   // the particle colour in use (FuryColours)
                fprintf(trace, "%.6f %.6f %d %.6f %.6f %.6f %.9g %u %.9g %.9g %d %d %d %d %d %d %d %.9g %d %d %.9g %.9g %.9g %.9g\n", t,
                        last ? (double)(now.QuadPart - last) / (double)freq.QuadPart : 0.0,
                        g_settings.music == kMusicMenu && g_has_theme ? k.theme->row_at(t) : -1,
                        L.music_pulse(), scene->exposure(), scene->exposure_luma(),
                        L.glow_mean(), scene->glow_byte(), scene->wave_pivot()[0], scene->wave_pivot()[1],
                        L.kind(), L.path(), L.mode(), L.frame(), L.frames(), L.cloud(), L.next_cloud(),
                        L.brightness(), L.fx_op(), L.fx_draws(), scene->exposure_adapted(), pcol[0], pcol[1], pcol[2]);
                fflush(trace);
            }
            last = now.QuadPart;
        }
        vkResetFences(g.device, 1, &s.fence);
        VkCommandBuffer cmds[6 + 32 + 1];   // Player::max_commands() (at most 32 segments), the blit
        uint32_t ncmds = scene->commands(*player, cmds);
        cmds[ncmds++] = s.blits[img];
        const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &s.acquired; si.pWaitDstStageMask = &wait;
        si.commandBufferCount = ncmds; si.pCommandBuffers = cmds;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s.done;
        vkQueueSubmit(g.queue, 1, &si, s.fence);
        drawn++;
        if (drawn == 1 || drawn == 2 || drawn == 10 || drawn == 60 || drawn == 300 || drawn == 600 || drawn == 1800 || drawn == 3600) {
            char b[48]; snprintf(b, sizeof b, "furia-lwp: frame %lld submitted", drawn);
            fury_mem_stage(b);
        }
        if (g_preview) {
            const FuryBackdrop& L = scene->logic();
            static int last_kind = -1, last_path = -1;
            if (L.kind() != last_kind || L.path() != last_path)
                live_log("preview: frame %lld: %s path %d, mode %d, %s -> %s\n", drawn,
                         L.kind() == FuryBackdrop::kMorph ? "morph" : L.kind() == FuryBackdrop::kDynamic ? "dynamic" : "static",
                         L.path(), L.mode(), scene->cloud_name(L.cloud()), scene->cloud_name(L.next_cloud()));
            last_kind = L.kind(); last_path = L.path();
            if (drawn % 600 == 0) live_log("preview: frame %lld drawn\n", drawn);
        }
        if (!shot_path.empty()) {   // this frame's image, before it is presented
            std::string why;
            vkWaitForFences(g.device, 1, &s.fence, VK_TRUE, UINT64_MAX);
            const bool ok = swap_shot(g, s, img, fury_wide(shot_path), why);
            const float* pcol = scene->logic().particle_colour();
            live_log("%s: frame %lld: shot %s %ux%u, frame at (%d,%d)-(%d,%d), particle colour %.9g %.9g %.9g: %s\n",
                     g_preview ? "preview" : "furia-lwp", drawn, shot_path.c_str(), s.extent.width, s.extent.height, s.dst0.x,
                     s.dst0.y, s.dst1.x, s.dst1.y, pcol[0], pcol[1], pcol[2], ok ? "written" : why.c_str());
            shot_path.clear();
        }
        VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &s.done;
        pi.swapchainCount = 1; pi.pSwapchains = &s.chain; pi.pImageIndices = &img;
        r = vkQueuePresentKHR(g.queue, &pi);
        if (g_attach_log && (drawn == 1 || drawn == 300)) {   // the attach log: the first present, and 5 s on
            alog("frame %lld: swapchain %ux%u, present mode %d, present result %d\n", drawn, s.extent.width, s.extent.height, (int)s.mode,
                 (int)r);
            attach_dump(drawn == 1 ? "after the first present" : "after 300 frames", k.wnd);
        }
        // FURY_PRESENT_TRACE=<file>: one line per presented frame: the time
        // vkQueuePresentKHR returned (s, the counter), the time spent in
        // vkAcquireNextImageKHR and from its return to the present's (ms:
        // the frame's logic, submit and present), the image, the chain's
        // image count and present mode.
        {
            static FILE* pt = nullptr;
            static bool tried = false;
            if (!tried) {
                tried = true;
                if (const char* e = getenv(g_preview ? "FURY_PREVIEW_PRESENT_TRACE" : "FURY_PRESENT_TRACE")) {
                    pt = fopen(e, g_relaunched ? "a" : "w");   // a relaunch appends
                    if (pt) fprintf(pt, "t_present acquire_ms to_present_ms image images mode\n");
                }
            }
            if (pt) {
                LARGE_INTEGER t; QueryPerformanceCounter(&t);
                fprintf(pt, "%.6f %.3f %.3f %u %zu %d\n", (double)t.QuadPart / (double)freq.QuadPart,
                        1e3 * (double)(acq1.QuadPart - acq0.QuadPart) / (double)freq.QuadPart,
                        1e3 * (double)(t.QuadPart - acq1.QuadPart) / (double)freq.QuadPart, img, s.images.size(), (int)s.mode);
                if (drawn % 60 == 0) fflush(pt);
            }
        }
        if (r != VK_SUCCESS && !g_preview) {
            alog("present result %d at frame %lld\n", (int)r, drawn);
            if (shell_check(k.wnd)) break;
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
            if (g_preview) live_log("preview: frame %lld: present %s, chain made anew\n", drawn, r == VK_SUBOPTIMAL_KHR ? "suboptimal" : "out of date");
            destroy_chain(g, s); make_chain(g, s, *player->output());
        } else if (r != VK_SUCCESS && g_preview) live_log("preview: frame %lld: present error %d\n", drawn, (int)r);
    }
    if (g_preview) live_log("preview: closed after %lld frames\n", drawn);
    destroy_chain(g, s);   // waits for the device to be idle
    vkDestroySemaphore(g.device, s.acquired, nullptr);
    vkDestroySemaphore(g.device, s.done, nullptr);
    vkDestroyFence(g.device, s.fence, nullptr);
    CloseHandle(timer);
    g_has_fx = false;
    return true;
}

// ---- the preview window -----------------------------------------------------

// Close, Esc, or a newer preview's WM_PREVIEW_CLOSE end the preview (play()
// sees g_quit between frames; the window goes when main ends).
static LRESULT CALLBACK preview_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_saver && !g_saver_parent) {
        if (msg == WM_SETCURSOR) { SetCursor(nullptr); return TRUE; }
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_LBUTTONDOWN ||
            msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_MOUSEWHEEL ||
            (msg == WM_ACTIVATEAPP && !wp)) { g_quit = true; return 0; }
        if (msg == WM_MOUSEMOVE && GetTickCount64() - g_saver_started > 1000) {
            POINT point; GetCursorPos(&point);
            if (abs(point.x - g_saver_mouse.x) > 4 || abs(point.y - g_saver_mouse.y) > 4) g_quit = true;
        }
        if (msg == WM_SYSCOMMAND && ((wp & 0xfff0) == SC_SCREENSAVE || (wp & 0xfff0) == SC_MONITORPOWER)) return 0;
    }
    switch (msg) {
    case WM_DESTROY: if (g_saver) g_quit = true; break;
    case WM_CLOSE: g_quit = true; return 0;
    case WM_KEYDOWN: if (wp == VK_ESCAPE) { g_quit = true; return 0; } break;
    case WM_ERASEBKGND: return 1;   // the swapchain covers it
    case WM_DPICHANGED: {
        const RECT* r = (const RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        const UINT dpi = GetDpiForWindow(h) ? GetDpiForWindow(h) : 96;
        ((MINMAXINFO*)lp)->ptMinTrackSize = { MulDiv(240, (int)dpi, 96), MulDiv(160, (int)dpi, 96) };
        return 0;
    }
    }
    if (msg == WM_PREVIEW_CLOSE) { g_quit = true; return 0; }
    return DefWindowProcW(h, msg, wp, lp);
}

// One preview at a time: an open one (its window class) is asked to close
// and waited for (10 s), then this one's window: "Preview: <name>", client
// 960x540 at 96 DPI scaled to the system DPI, centred on the work area of
// the monitor under the cursor.
static HWND open_preview_window(HINSTANCE inst)
{
    for (int i = 0; i < 8; i++) {
        HWND old = FindWindowW(kPreviewClass, nullptr);
        if (!old) old = FindWindowW(kPreviewClassOld, nullptr);
        if (!old) break;
        DWORD pid = 0;
        GetWindowThreadProcessId(old, &pid);
        HANDLE ph = OpenProcess(SYNCHRONIZE, FALSE, pid);
        PostMessageW(old, WM_PREVIEW_CLOSE, 0, 0);
        const DWORD w = ph ? WaitForSingleObject(ph, 10000) : WAIT_FAILED;
        if (ph) CloseHandle(ph);
        live_log("preview: asked the preview open before (pid %lu) to close: %s\n", pid,
                 w == WAIT_OBJECT_0 ? "it exited" : "it did not exit in 10 s");
        if (w != WAIT_OBJECT_0) break;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = preview_proc; wc.hInstance = inst; wc.lpszClassName = kPreviewClass;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);   // the tray's: the program has no icon of its own
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    const size_t sl = g_preview_file.find_last_of(L"\\/");
    std::wstring name = sl == std::wstring::npos ? g_preview_file : g_preview_file.substr(sl + 1);
    if (name.size() > 8 && !_wcsicmp(name.c_str() + name.size() - 8, L".points2")) name.resize(name.size() - 8);
    POINT pt; GetCursorPos(&pt);
    HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(hm, &mi);
    UINT dx = 96, dy = 96;
    typedef HRESULT(WINAPI * GetDpi)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE sh = LoadLibraryW(L"shcore.dll"))
        if (GetDpi f = (GetDpi)(void*)GetProcAddress(sh, "GetDpiForMonitor")) f(hm, 0, &dx, &dy);
    const DWORD style = WS_OVERLAPPEDWINDOW;
    RECT r{ 0, 0, MulDiv(960, (int)dx, 96), MulDiv(540, (int)dx, 96) };
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dx);
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    HWND h = CreateWindowExW(0, kPreviewClass, (L"Preview: " + name).c_str(), style,
                             mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2,
                             mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2, ww, wh, nullptr, nullptr, inst, nullptr);
    ShowWindow(h, SW_SHOWNORMAL);
    UpdateWindow(h);
    live_log("preview: pid %lu, command line %s\n", GetCurrentProcessId(), fury_utf8(GetCommandLineW()).c_str());
    return h;
}

static HWND open_saver_window(HINSTANCE inst)
{
    WNDCLASSW wc{}; wc.lpfnWndProc = preview_proc; wc.hInstance = inst;
    wc.lpszClassName = L"FURIA-LWP.ScreenSaver";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    RECT rect{};
    if (g_saver_parent) GetClientRect(g_saver_parent, &rect);
    else { rect.left = GetSystemMetrics(SM_XVIRTUALSCREEN); rect.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
           rect.right = rect.left + GetSystemMetrics(SM_CXVIRTUALSCREEN); rect.bottom = rect.top + GetSystemMetrics(SM_CYVIRTUALSCREEN); }
    GetCursorPos(&g_saver_mouse);
    g_saver_started = GetTickCount64();
    HWND window = CreateWindowExW(g_saver_parent ? 0 : WS_EX_TOPMOST, wc.lpszClassName, L"FURIA-LWP",
        (g_saver_parent ? WS_CHILD : WS_POPUP) | WS_VISIBLE,
        rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, g_saver_parent, nullptr, inst, nullptr);
    if (window && !g_saver_parent) { SetForegroundWindow(window); SetFocus(window); }
    return window;
}

// ---- main -------------------------------------------------------------------

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    fury_mem_stage("furia-lwp: start");   // FURY_MEM_LOG
    // --preview <file.points2>: one model in an ordinary window (the settings
    // window's Preview), beside the wallpaper: no single-instance mutex, no
    // tray, no settings window, nothing written (settings.ini is read as it
    // is), the test hooks of the settings window ignored (they are inherited
    // from the process that started it).
    {
        int n = 0;
        wchar_t** a = CommandLineToArgvW(GetCommandLineW(), &n);
        for (int i = 1; a && i + 1 < n; i++)
            if (!wcscmp(a[i], L"--preview")) { g_preview = true; g_preview_file = a[i + 1]; }
        wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const size_t length = wcslen(exe);
        const bool scr = length >= 4 && !_wcsicmp(exe + length - 4, L".scr");
        if ((scr && !g_preview) || (n > 1 && (a[1][0] == L'/' || a[1][0] == L'-') &&
                    a[1][1] && (!a[1][2] || a[1][2] == L':') && wcschr(L"sSpPcC", a[1][1]))) {
            const wchar_t mode = n > 1 ? (wchar_t)towlower(a[1][1]) : L'c';
            if (mode != L's' && mode != L'p' && mode != L'c') { LocalFree(a); return 1; }
            g_saver = g_preview = true;
            g_saver_config = mode == L'c';
            if (mode == L'p') {
                const wchar_t* value = a[1][2] == L':' ? a[1] + 3 : n > 2 ? a[2] : L"";
                wchar_t* end = nullptr;
                const unsigned long long handle = wcstoull(value, &end, 10);
                g_saver_parent = (HWND)(uintptr_t)handle;
                if (!*value || !end || *end || !IsWindow(g_saver_parent)) { LocalFree(a); return 1; }
            }
        }
        if (a) LocalFree(a);
    }
    // Tests (settings_window.h): the window captured, or driven by a script.
    const char* shot_env = g_preview ? nullptr : getenv("FURY_SETTINGS_SHOT");
    const char* actions_env = g_preview ? nullptr : getenv("FURY_SETTINGS_ACTIONS");
    const bool shot = shot_env && *shot_env;
    const bool headless = shot || (actions_env && *actions_env && getenv("FURY_SETTINGS_HEADLESS") &&
                                   !strcmp(getenv("FURY_SETTINGS_HEADLESS"), "1"));
    // One wallpaper: FURIA-LWP's mutex, and the pre-rename build's
    // (fury_background.exe), held too so that neither starts beside the other.
    HANDLE single = nullptr, single_old = nullptr;
    if (!headless && !g_preview) {
        single = CreateMutexW(nullptr, TRUE, L"FURIA-LWP.single");
        if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
        single_old = CreateMutexW(nullptr, TRUE, L"FuryBackground.single");
        if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    {
        MONITORINFO pmi{ sizeof pmi };
        if (GetMonitorInfoW(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &pmi)) {
            const long mw = pmi.rcMonitor.right - pmi.rcMonitor.left;
            const long mh = pmi.rcMonitor.bottom - pmi.rcMonitor.top;
            if (mw > 0 && mh > 0) { g_mon_w = (uint32_t)mw; g_mon_h = (uint32_t)mh; }
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   // WASAPI (music.h)
    InitializeCriticalSection(&g_lock);
    fury_mem_stage("furia-lwp: COM");
    resolve_settings_path(!g_preview);
    // The preview (a child) reads the same file: handed down as FURY_SETTINGS_INI.
    if (!g_preview) SetEnvironmentVariableW(L"FURY_SETTINGS_INI", g_settings_path.c_str());
    live_log("%s: settings %s\n", g_preview ? "preview" : "furia-lwp", fury_utf8(g_settings_path).c_str());
    g_settings = load_settings();

    int argc0 = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc0);
    int argc = 0;   // --settings taken out
    bool attach_log = false;
    for (int i = 0; i < argc0; i++) {
        if (g_saver && i) continue;   // /s, /p HWND, /c[:HWND] are never data arguments
        if (i && !wcscmp(argv[i], L"--settings")) g_open_settings = !g_preview;
        else if (i && !wcscmp(argv[i], L"--attach-log")) attach_log = !g_preview;
        else if (i && i + 1 < argc0 && !wcscmp(argv[i], L"--preview")) i++;   // taken above
        else argv[argc++] = argv[i];
    }
    auto narrow = [](const wchar_t* w) { char b[1024]; WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, nullptr, nullptr); return std::string(b); };
    const char* fx_env = getenv("FURY_FX");
    std::string base, envs, data;
    Data given, d720, d1080;
    const bool args = argc > 3;
    if (args) { given = { narrow(argv[1]), narrow(argv[2]) }; envs = narrow(argv[3]); }
    else {
        // The shipped data (tools/make_data.py): data/ beside the exe or one
        // folder up; else the private folder (the developer's), as before.
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::string dir = narrow(exe);
        dir = dir.substr(0, dir.find_last_of("\\/"));
        for (const std::string& b : { dir, dir + "/.." })
            if (exists(b + "/data/720.rec") && exists(b + "/data/720.spv") && exists(b + "/data/fury.env")) { data = b + "/data"; break; }
        for (const std::string& b : { dir, dir + "/.." })
            if (data.empty() && exists(b + "/GAME_DERIVED_do_not_share/pin/static.frame.rec")) { base = b; break; }
    }
    g_model_root = find_model_root();
    if (!args) {
        if (!data.empty()) {
            envs = data + "/fury.env";
            d720 = { data + "/720.rec", data + "/720.spv" };
            if (exists(data + "/1080.rec") && exists(data + "/1080.spv")) { d1080 = { data + "/1080.rec", data + "/1080.spv" }; g_has_1080 = true; }
        } else if (!base.empty()) {
            envs = base + "/GAME_DERIVED_do_not_share/extracted/fury.envsettings";
            find_record(base, 720, fx_env, d720);
            g_has_1080 = find_record(base, 1080, fx_env, d1080);
        }
    }
    // FURY_OPEN_LOG=<file> (tests): the data files this run opens, one a line.
    if (const char* ol = getenv("FURY_OPEN_LOG"))
        if (FILE* f = fopen(ol, "w")) {
            fprintf(f, "data %s\nbase %s\nenvsettings %s\n720 %s %s\n1080 %s %s\nmodels %s\n", data.c_str(), base.c_str(), envs.c_str(),
                    d720.rec.c_str(), d720.spv.c_str(), d1080.rec.c_str(), d1080.spv.c_str(), fury_utf8(g_model_root).c_str());
            fclose(f);
        }
    LocalFree(argv);
    {
        std::string cerr;   // the game's two colours, for the settings window's swatches
        g_has_env_colours = !envs.empty() && g_env_colours.load(envs, cerr);
    }

    // The menu theme's table: the data folder's eq/ (with a given record,
    // eq/ beside the envsettings' folder, extracted/).
    FuryMenuTheme theme;
    {
        const size_t c = envs.find_last_of("\\/");
        const std::string eq = !data.empty() ? data
                             : !base.empty() ? base + "/GAME_DERIVED_do_not_share/eq"
                             : (c == std::string::npos ? std::string(".") : envs.substr(0, c)) + "/../eq";
        std::string terr;
        g_has_theme = theme.load(eq + "/fury_menu_eq.bin", terr);
    }
    fury_mem_stage("furia-lwp: settings, colours, menu theme");
    if (g_settings.music < 0 || (g_settings.music == kMusicMenu && !g_has_theme))
        g_settings.music = g_has_theme ? kMusicMenu : kMusicNone;
    if (!args) g_has_1080 = g_has_1080 && !d720.rec.empty();
    else g_has_1080 = false;   // a given record plays whatever the item says

    if (headless) {
        // No wallpaper: whether the record is a spliced one is told by its
        // name here (fx/modes_fx*, static_fx), not by preparing it.
        const std::string& r = args ? given.rec : (g_settings.res != 720 && g_has_1080) ? d1080.rec : d720.rec;
        const size_t slash = r.find_last_of("\\/");
        g_has_fx = !data.empty() || r.find("fx", slash == std::string::npos ? 0 : slash) != std::string::npos;   // data/: spliced
        int rc = 0;
        std::string err, log;
        if (shot) {
            const int dpi = getenv("FURY_SETTINGS_DPI") ? atoi(getenv("FURY_SETTINGS_DPI")) : 0;
            const std::string p = shot_env;
            if (!settings_shot(settings_host(), std::wstring(p.begin(), p.end()), dpi, err)) rc = 1;
            log = err;
        } else {
            if (getenv("FURY_SETTINGS_DPI")) settings_set_dpi_override(atoi(getenv("FURY_SETTINGS_DPI")));
            if (!settings_actions(settings_host(), actions_env, log)) rc = 1;
            settings_close();
        }
        if (const char* lp = getenv("FURY_SETTINGS_LOG"))
            if (FILE* f = fopen(lp, "w")) { fputs(log.c_str(), f); fprintf(f, "rc=%d\n", rc); fclose(f); }
        CoUninitialize();
        return rc;
    }

    if (g_saver_config) {
        g_has_fx = !data.empty();
        settings_open(settings_host());
        while (settings_is_open()) Sleep(50);   // the configuration window owns this process's lifetime
        settings_close();
        CoUninitialize();
        return 0;
    }
    if (g_saver) {
        g_settings.pause_fullscreen = false;
        g_settings.pause_covered = false;
        // Never prompt for loopback audio from the system screensaver host.
        g_settings.music = g_has_theme ? kMusicMenu : kMusicNone;
    }
    HWND control = nullptr;
    NOTIFYICONDATAW nid{ sizeof nid };
    Desk k{};
    k.inst = inst;
    if (!g_preview) {
    // The control window: tray icon and its menu.
    WNDCLASSW cc{}; cc.lpfnWndProc = control_proc; cc.hInstance = inst; cc.lpszClassName = L"FURIA-LWP.Control";
    RegisterClassW(&cc);
    // A hidden top-level window, not a message-only one: those do not get
    // the shell's broadcast TaskbarCreated.
    control = CreateWindowW(cc.lpszClassName, L"FURIA-LWP", 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_wm_taskbar = RegisterWindowMessageW(L"TaskbarCreated");
    g_relaunched = getenv("FURY_RELAUNCHED") != nullptr;
    // FURY_SETTINGS_ACTIONS with the wallpaper running: the script on a
    // thread of its own once the first record plays (it opens the window);
    // "exit" ends the program.
    struct ActionCtx { std::string script; HWND control; };
    static ActionCtx actx;
    if (actions_env && *actions_env) {
        actx = { actions_env, control };
        CreateThread(nullptr, 0, [](void*) -> DWORD {
            for (int i = 0; i < 600 && !g_playing; i++) Sleep(50);
            std::string script = actx.script, log;
            const size_t ex = script.find("exit");
            const bool quit = ex != std::string::npos;
            if (quit) script.erase(ex, 4);
            const bool ok = settings_actions(settings_host(), script, log);
            if (const char* lp = getenv("FURY_SETTINGS_LOG"))
                if (FILE* f = fopen(lp, "w")) { fputs(log.c_str(), f); fprintf(f, "rc=%d\n", ok ? 0 : 1); fclose(f); }
            if (quit) { settings_close(); PostMessageW(actx.control, WM_TEST_EXIT, 0, 0); }
            return 0;
        }, nullptr, 0, nullptr);
    }
    nid.hWnd = control; nid.uID = 1; nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY; nid.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"FURIA-LWP");
    g_nid = nid;   // shell_check adds it again
    const bool tray_added = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;

    // The background window, behind the icons, over the primary monitor.
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = inst; wc.lpszClassName = L"FURIA-LWP";
    RegisterClassW(&wc);
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
    k.mon = mi.rcMonitor;
    DEVMODEW dm{}; dm.dmSize = sizeof dm;
    k.hz = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 ? (int)dm.dmDisplayFrequency : 60;
    // The attach log (find_wallpaper_parent): FURY_ATTACH_LOG=<file>, or attach.log beside the exe.
    // Appended to after a relaunch (the process before wrote it).
    if (const char* p = getenv("FURY_ATTACH_LOG")) { if (*p) g_attach_log = fopen(p, g_relaunched ? "a" : "w"); }
    else if (attach_log) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring path = exe;
        path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"attach.log";
        g_attach_log = _wfopen(path.c_str(), g_relaunched ? L"a" : L"w");
    }
    if (g_relaunched) alog("== relaunched after the shell restarted: pid %lu\n", GetCurrentProcessId());
    alog_windows_version();
    // No shell yet (Explorer not running): wait for one, idle, rather than
    // fail to make the window. Nothing changes when Progman is there.
    if (!FindWindowW(L"Progman", nullptr)) {
        alog("no Progman: waiting for the shell\n");
        if (!wait_for_shell(false)) {
            Shell_NotifyIconW(NIM_DELETE, &nid);
            if (g_attach_log) { alog("exit while waiting\n"); fclose(g_attach_log); }
            CoUninitialize();
            ReleaseMutex(single_old);
            ReleaseMutex(single);
            return 0;
        }
        g_taskbar = false;
        if (!tray_added) Shell_NotifyIconW(NIM_ADD, &nid);
    }
    HWND parent = find_wallpaper_parent();
    k.wnd = CreateWindowExW(WS_EX_NOACTIVATE | (g_attach.layered ? WS_EX_LAYERED : 0), wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE,
                            k.mon.left - GetSystemMetrics(SM_XVIRTUALSCREEN), k.mon.top - GetSystemMetrics(SM_YVIRTUALSCREEN),
                            k.mon.right - k.mon.left, k.mon.bottom - k.mon.top, parent, nullptr, inst, nullptr);
    alog("CreateWindowExW: %p (error %lu)\n", (void*)k.wnd, k.wnd ? 0ul : GetLastError());
    if (g_attach.layered && k.wnd) {
        const BOOL ok = SetLayeredWindowAttributes(k.wnd, 0, 255, LWA_ALPHA);
        alog("SetLayeredWindowAttributes: %s (error %lu)\n", ok ? "ok" : "FAILED", ok ? 0ul : GetLastError());
    }
    if (g_attach.progman && k.wnd) attach_place(k.wnd);
    attach_dump("our window made", k.wnd);
    } else {
        k.wnd = g_saver ? open_saver_window(inst) : open_preview_window(inst);
        if (!k.wnd) { CoUninitialize(); return 1; }
        k.hz = 60;
        HMONITOR hm = MonitorFromWindow(k.wnd, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFOEXW mx{};
        mx.cbSize = sizeof mx;
        DEVMODEW dm{}; dm.dmSize = sizeof dm;
        if (GetMonitorInfoW(hm, &mx) && EnumDisplaySettingsW(mx.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
            k.hz = (int)dm.dmDisplayFrequency;
        k.mon = mx.rcMonitor;
    }

    fury_mem_stage("furia-lwp: tray, windows");
    Gpu g;
    std::string err;
    auto fail = [&](const std::string& what) {
        if (g_saver) { live_log("screensaver: %s\n", what.c_str()); return 1; }
        if (g_preview) MessageBoxW(k.wnd, fury_wide(what).c_str(), L"FURIA-LWP preview", MB_ICONERROR);
        else MessageBoxA(nullptr, what.c_str(), "FURIA-LWP", MB_ICONERROR);
        return 1;
    };
    int rc = 0;
    FuryEnv env;
    LoopbackBands music;
    k.music = &music;
    k.theme = &theme;
    QueryPerformanceCounter(&k.t0);
    // The particle draw instanced from the model set (FuryScene::load_models,
    // model_set); the last fallback <envsettings' folder>/points2, beside
    // fury.envsettings in extracted/ (UTF-8, as envs).
    const size_t cut = envs.find_last_of("\\/");
    g_legacy_points2 = (cut == std::string::npos ? std::string(".") : envs.substr(0, cut)) + "/points2";
    if (!data.empty()) g_has_fx = true;   // the shipped records are the spliced ones (the window before the first frame)
    if (!args && d720.rec.empty()) rc = fail("No data: data/720.rec, 720.spv and fury.env (tools/make_data.py) next to the exe or one folder up");
    else if (!env.load(envs, err)) rc = fail(err);
    else if (fury_mem_stage("furia-lwp: before the Vulkan instance"), !g.init(true, err)) rc = fail(err);
    else {
        fury_mem_stage("furia-lwp: Vulkan instance and device");
        g_discrete_gpu = g.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        if (k.mon.right > k.mon.left && k.mon.bottom > k.mon.top) {
            g_mon_w = (uint32_t)(k.mon.right - k.mon.left);
            g_mon_h = (uint32_t)(k.mon.bottom - k.mon.top);
        }
        VkWin32SurfaceCreateInfoKHR sci{ VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        sci.hinstance = inst; sci.hwnd = k.wnd;
        VkBool32 ok = VK_FALSE;
        if (vkCreateWin32SurfaceKHR(g.instance, &sci, nullptr, &k.surface) != VK_SUCCESS ||
            (vkGetPhysicalDeviceSurfaceSupportKHR(g.phys, g.family, k.surface, &ok), !ok)) {
            rc = fail(g_preview ? "cannot present to the preview window" : "cannot present to the desktop window");
        }
        // One record at a time; a change of the resolution item ends play()
        // and the other is prepared, in this process. A high-res scale that
        // fails falls back to 1080p; a 1080p record that cannot be prepared
        // falls back to 720p.
        while (rc == 0 && !g_quit && !g_shell_lost) {
            uint32_t rw = 1280, rh = 720; bool hd = false;
            if (!args) resolve_win_resolution(g_settings.res, g_mon_w, g_mon_h, g_discrete_gpu, g_has_1080, g_preview && (!g_saver || g_saver_parent), rw, rh, hd);
            g_res = (int)rh;
            const Data& d = args ? given : hd ? d1080 : d720;
            if (!play(g, k, d, env, args, rw, rh, hd, err)) {
                if (g_preview_bad) {
                    live_log("preview: the file is rejected: %s", err.c_str());
                    rc = fail("This file cannot be previewed:\n" + err);
                    break;
                }
                if (hd && (rw > 1920 || rh > 1080)) {
                    live_log("furia-lwp: %ux%u failed (%s): falling back to 1080p\n", rw, rh, err.c_str());
                    EnterCriticalSection(&g_lock);
                    g_settings.res = 1080;
                    LeaveCriticalSection(&g_lock);
                    continue;
                }
                if (hd) { g_has_1080 = false; continue; }
                rc = fail(err);
            }
        }
        if (k.surface) vkDestroySurfaceKHR(g.instance, k.surface, nullptr);
    }
    settings_close();
    g.destroy();
    if (!g_preview) Shell_NotifyIconW(NIM_DELETE, &nid);
    DestroyWindow(k.wnd);
    if (g_attach.hidden) ShowWindow(g_attach.hidden, SW_SHOWNA);   // FURY_ATTACH=progman's test
    // The shell ended under us: wait for the next one, then start anew
    // (the mutexes let go first, so that the new process may take them).
    if (g_shell_lost && !g_quit && wait_for_shell(true)) {
        ReleaseMutex(single_old); CloseHandle(single_old);
        ReleaseMutex(single); CloseHandle(single);
        relaunch();
        if (g_attach_log) { alog("exit for the relaunch\n"); fclose(g_attach_log); }
        CoUninitialize();
        return rc;
    }
    if (g_attach_log) { alog("exit\n"); fclose(g_attach_log); }
    // Leave the desktop as it was: the shell repaints the wallpaper (not for
    // a preview, which never drew there; the wallpaper may be running).
    if (!g_preview) SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, nullptr, SPIF_SENDCHANGE);
    CoUninitialize();
    ReleaseMutex(single_old);
    ReleaseMutex(single);
    return rc;
}
