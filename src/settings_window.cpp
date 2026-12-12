#include "settings_window.h"
#include "fury_models.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <vssym32.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

// ---- the Run key --------------------------------------------------------------

static const wchar_t* const kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static std::wstring run_value_name()
{
    if (const wchar_t* e = _wgetenv(L"FURY_RUN_VALUE")) if (*e) return e;
    return L"FURIA-LWP";
}

// The name before the rename (fury_background.exe, "FuryBackground"): read as
// "on", replaced by run_value_name() at the next write. Under FURY_RUN_VALUE
// (tests) it is FURY_RUN_VALUE_OLD, or none, never the real old value.
static std::wstring run_old_name()
{
    if (const wchar_t* e = _wgetenv(L"FURY_RUN_VALUE")) if (*e) {
        const wchar_t* o = _wgetenv(L"FURY_RUN_VALUE_OLD");
        return o ? o : L"";
    }
    return L"FuryBackground";
}

static std::wstring run_command()
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    // The screensaver's Configure dialog shares wallpaper settings. Open at
    // Login must launch the adjacent wallpaper executable, not .scr Configure.
    std::wstring path = exe;
    if (path.size() >= 4 && !_wcsicmp(path.c_str() + path.size() - 4, L".scr")) {
        path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"furia-lwp.exe";
        return L"\"" + path + L"\"";
    }
    return std::wstring(L"\"") + exe + L"\"";
}

// The value as stored under name, or empty when there is none.
static std::wstring run_stored(const std::wstring& name)
{
    if (name.empty()) return std::wstring();
    wchar_t buf[2 * MAX_PATH] = {};
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, name.c_str(), RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
        return std::wstring();
    return buf;
}
static std::wstring run_stored() { return run_stored(run_value_name()); }

bool settings_run_enabled() { return !run_stored().empty() || !run_stored(run_old_name()).empty(); }

bool settings_set_run(bool on)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return false;
    LONG r = ERROR_SUCCESS;
    if (on) {
        const std::wstring v = run_command();
        r = RegSetValueExW(k, run_value_name().c_str(), 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, run_value_name().c_str());
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    // The old name goes once the new one is written (or both are off), so
    // the two never stay side by side.
    const std::wstring old = run_old_name();
    if (r == ERROR_SUCCESS && !old.empty()) {
        r = RegDeleteValueW(k, old.c_str());
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

// ---- the controls -------------------------------------------------------------

enum {
    IDC_RES = 100, IDC_GLITCH, IDC_RUN, IDC_SLIDER, IDC_SLIDER_VAL, IDC_SOURCE,
    IDC_DEFAULT, IDC_SAVE, IDC_APPLY, IDC_TREE, IDC_OPENFOLDER, IDC_STATUS, IDC_PREVIEW, IDC_HOLD,
    IDC_COL_GAME, IDC_COL_HUE, IDC_COL_CUSTOM, IDC_HUE, IDC_HUE_VAL, IDC_PICK_P, IDC_PICK_R,
    IDC_SW_HUE_P, IDC_SW_HUE_R, IDC_SW_P, IDC_SW_R, IDC_MORPH_WAIT,
    IDC_FX = 200   // + the key's index in FuryEffects::kKeys
};

// The [effects] keys as the window shows them: group, label, a hint under it.
enum { G_MUSIC, G_PARTICLES, G_CAMERA, G_POST };
struct FxItem { const char* key; int group; const wchar_t* label; const wchar_t* hint; };
static const FxItem kFx[] = {
    { "music",          G_MUSIC,     L"React to music",                  L"Off: no reaction to any source (as Music: none)." },
    { "particle_pulse", G_MUSIC,     L"Particle pulse",                  nullptr },
    { "glow_pulse",     G_MUSIC,     L"Glow attack (the halo flares on the beat)", nullptr },
    { "wave",           G_MUSIC,     L"Wave follows the music",          nullptr },
    { "colour_ramp",    G_PARTICLES, L"Colour ramp",                     nullptr },
    { "fog",            G_PARTICLES, L"Fog",                             nullptr },
    { "dof",            G_PARTICLES, L"Depth of field",
                                     L"Fog and depth of field show on some static and dynamic shots only." },
    { "start_pulse",    G_PARTICLES, L"Brightness pulse at start-up",    nullptr },
    { "camera_motion",  G_CAMERA,    L"Camera motion",                   L"Off: each shot holds its first camera position." },
    { "paths_static",   G_CAMERA,    L"Static shots",                    nullptr },
    { "paths_morph",    G_CAMERA,    L"Morphing shots",                  nullptr },
    { "paths_dynamic",  G_CAMERA,    L"Dynamic shots",                   L"All three off counts as all on." },
    { "trail",          G_POST,      L"Trail (particle afterimage)",     nullptr },
    { "glow",           G_POST,      L"Glow halo",                       nullptr },
    { "band",           G_POST,      L"Smear band",                      nullptr },
    { "scanlines",      G_POST,      L"Scanlines",                       nullptr },
    { "bloom",          G_POST,      L"Bloom",                           nullptr },
    { "exposure",       G_POST,      L"Auto exposure",                   L"Off: brightness held at the recorded level." },
    { "start_effect",   G_POST,      L"Start effect (a glitch at launch)", nullptr },
};
static const int kNumFx = (int)(sizeof kFx / sizeof kFx[0]);

static int key_index(const char* key)
{
    for (int i = 0; FuryEffects::kKeys[i]; i++)
        if (!strcmp(FuryEffects::kKeys[i], key)) return i;
    return -1;
}

static const wchar_t* source_name(int m) { return m == 0 ? L"menu theme" : m == 1 ? L"PC audio" : L"none"; }

// ---- the window ---------------------------------------------------------------

namespace {

struct Window {
    SettingsHost host;
    HWND wnd = nullptr;
    int dpi = 96;
    HFONT font = nullptr;
    SettingsView applied;         // what the host has (at open, then at each Apply)
    int music = 0;                // the source Apply will give (Default may change it)
    bool run_on = false;          // the Run key's state as last read or written
    // every control, for layout: kind 0 group box, 1 checkbox/radio, 2 hint,
    // 3 label, 4 slider, 5 push button, 6 etched line, 7 tree
    struct Ctl { HWND h; int kind; };
    std::vector<Ctl> ctls;
    HWND groups[8]{};
    HWND fx_box[32]{}, fx_hint[32]{};
    HWND res_combo = nullptr, res_hint = nullptr, glitch = nullptr, run = nullptr, slider = nullptr, slider_val = nullptr,
         slider_label = nullptr, slider_hint = nullptr, source = nullptr, glitch_hint = nullptr, res_label = nullptr,
         post_note = nullptr, bdefault = nullptr, bsave = nullptr, bapply = nullptr;
    // The model tree: the root's scan (fury_models_scan, pre-order), each
    // node's item and checkbox state (0 unchecked, 1 checked, 2 partly: some
    // descendants checked), the state images at the window's DPI.
    HWND tree = nullptr, open_folder = nullptr, preview = nullptr, models_hint = nullptr, status = nullptr;
    HWND hold_label = nullptr, hold = nullptr, hold_val = nullptr, hold_hint = nullptr;   // the model hold
    HWND wait_label = nullptr, wait = nullptr, wait_val = nullptr;   // the morph wait (hold_hint covers both)
    // The colours: the three choices, the hue slider and its two swatches,
    // the custom colours' swatches and buttons; col: the values they edit
    // (the hue and the custom pair are kept whatever the mode).
    HWND col_game = nullptr, col_hue = nullptr, col_custom = nullptr, hue = nullptr, hue_val = nullptr,
         sw_hue[2]{}, sw_cus[2]{}, pick[2]{}, colours_hint = nullptr;
    FuryColours col;
    HIMAGELIST states = nullptr;
    std::vector<FuryModelNode> nodes;
    std::vector<HTREEITEM> items;
    std::vector<int> mstate;
};

Window g_w;
std::atomic<bool> g_open{ false };
HANDLE g_thread = nullptr;
HANDLE g_ready = nullptr;          // set once the window shows (or failed)
int g_dpi_override = 0;

int S(int v) { return MulDiv(v, g_w.dpi, 96); }

HWND add(int kind, const wchar_t* cls, const wchar_t* text, DWORD style, int id)
{
    HWND h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, g_w.wnd,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    g_w.ctls.push_back({ h, kind });
    return h;
}

HWND add_check(const wchar_t* text, int id)
{
    return add(1, L"BUTTON", text, BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, id);
}

HWND add_hint(const wchar_t* text) { return add(2, L"STATIC", text, SS_LEFT | SS_NOPREFIX, -1); }

void set_check(HWND h, bool on) { SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }
bool checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }

int selected_res()
{
    const LRESULT idx = SendMessageW(g_w.res_combo, CB_GETCURSEL, 0, 0);
    if (idx == CB_ERR) return 0;
    const LRESULT data = SendMessageW(g_w.res_combo, CB_GETITEMDATA, (WPARAM)idx, 0);
    return data == CB_ERR ? 0 : (int)data;
}

bool select_res(int target)
{
    const LRESULT cnt = SendMessageW(g_w.res_combo, CB_GETCOUNT, 0, 0);
    for (LRESULT i = 0; i < cnt; i++) {
        if ((int)SendMessageW(g_w.res_combo, CB_GETITEMDATA, (WPARAM)i, 0) == target) {
            SendMessageW(g_w.res_combo, CB_SETCURSEL, (WPARAM)i, 0);
            return true;
        }
    }
    if (cnt > 0) SendMessageW(g_w.res_combo, CB_SETCURSEL, 0, 0);
    return false;
}

// The model hold's steps (seconds; finer at the low end): 0 is the game's.
const int kHoldSteps[] = { 0, 5, 10, 15, 20, 30, 45, 60, 90, 120, 180, 240, 300, 420, 600 };
const int kNumHold = (int)(sizeof kHoldSteps / sizeof kHoldSteps[0]);

std::wstring hold_text(int sec)
{
    if (sec <= 0) return L"game";
    if (sec < 60) return std::to_wstring(sec) + L" s";
    return std::to_wstring(sec / 60) + L" min" + (sec % 60 ? L" " + std::to_wstring(sec % 60) + L" s" : L"");
}

int hold_step(float sec)   // the nearest step
{
    int best = 0;
    for (int i = 1; i < kNumHold; i++)
        if (fabsf((float)kHoldSteps[i] - sec) < fabsf((float)kHoldSteps[best] - sec)) best = i;
    return best;
}

void show_hold_value()
{
    const int i = (int)SendMessageW(g_w.hold, TBM_GETPOS, 0, 0);
    SetWindowTextW(g_w.hold_val, hold_text(kHoldSteps[i < 0 ? 0 : i >= kNumHold ? kNumHold - 1 : i]).c_str());
}

// The morph wait's steps (seconds; FuryBackdrop::set_morph_wait): 0 is the game's.
const int kWaitSteps[] = { 0, 10, 15, 20, 30, 45, 60, 90, 120, 180, 300, 600 };
const int kNumWait = (int)(sizeof kWaitSteps / sizeof kWaitSteps[0]);

int wait_step(float sec)   // the nearest step
{
    int best = 0;
    for (int i = 1; i < kNumWait; i++)
        if (fabsf((float)kWaitSteps[i] - sec) < fabsf((float)kWaitSteps[best] - sec)) best = i;
    return best;
}

int wait_seconds()   // the slider's step, in seconds
{
    const int i = (int)SendMessageW(g_w.wait, TBM_GETPOS, 0, 0);
    return kWaitSteps[i < 0 ? 0 : i >= kNumWait ? kNumWait - 1 : i];
}

void show_wait_value() { SetWindowTextW(g_w.wait_val, hold_text(wait_seconds()).c_str()); }

void show_slider_value()
{
    const int p = (int)SendMessageW(g_w.slider, TBM_GETPOS, 0, 0);
    wchar_t b[16];
    swprintf(b, 16, L"%d.%d", p / 10, p % 10);
    SetWindowTextW(g_w.slider_val, b);
}

void show_source(bool pending)
{
    wchar_t b[128];
    swprintf(b, 128, L"Music source: %ls%ls (the tray menu chooses it)", source_name(g_w.music),
             pending ? L", on Apply" : L"");
    SetWindowTextW(g_w.source, b);
}

// ---- the colours -------------------------------------------------------------------

// The game's colour i (0 particles, 1 ramp): the envsettings', or a grey.
const float* game_colour(int i)
{
    static const float grey[3] = { 0.5f, 0.5f, 0.5f };
    return g_w.host.has_game_colours ? g_w.host.game_colours[i] : grey;
}

// How a swatch shows a linear colour (the particle programs' colours are
// linear; the game writes sRGB): scaled so its peak channel is full (the
// brightness is the game's whatever the hue), then sRGB-encoded.
COLORREF swatch_rgb(const float c[3])
{
    const float m = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
    int out[3] = { 0, 0, 0 };
    for (int k = 0; k < 3 && m > 0.0f; k++) {
        const double x = (double)c[k] / m;
        const double e = x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055;
        out[k] = (int)(e * 255.0 + 0.5);
        out[k] = out[k] < 0 ? 0 : out[k] > 255 ? 255 : out[k];
    }
    return RGB(out[0], out[1], out[2]);
}

// The colours `c` gives (fury_colours_resolve), in the swatches' terms.
void colours_of(const FuryColours& c, COLORREF out[2])
{
    float p[3], r[3];
    fury_colours_resolve(c, game_colour(0), game_colour(1), p, r);
    out[0] = swatch_rgb(p);
    out[1] = swatch_rgb(r);
}

int col_mode()
{
    return checked(g_w.col_hue) ? FuryColours::kHue : checked(g_w.col_custom) ? FuryColours::kCustom : FuryColours::kGame;
}

// What the controls give: the mode chosen, the slider's hue, the custom pair.
FuryColours read_colours()
{
    FuryColours c = g_w.col;
    c.mode = col_mode();
    c.hue = (float)SendMessageW(g_w.hue, TBM_GETPOS, 0, 0);
    return c;
}

// The swatches' colours as drawn: hue (the slider's shift), custom.
void swatch_colours(COLORREF hue[2], COLORREF custom[2])
{
    FuryColours h = read_colours(), c = h;
    h.mode = FuryColours::kHue;
    c.mode = FuryColours::kCustom;
    colours_of(h, hue);
    colours_of(c, custom);
}

void show_colours_state()
{
    Window& w = g_w;
    const int m = col_mode();
    wchar_t b[16];
    swprintf(b, 16, L"%d\x00B0", (int)SendMessageW(w.hue, TBM_GETPOS, 0, 0));
    SetWindowTextW(w.hue_val, b);
    for (HWND h : { w.hue, w.hue_val, w.sw_hue[0], w.sw_hue[1] }) EnableWindow(h, m == FuryColours::kHue);
    for (HWND h : { w.pick[0], w.pick[1], w.sw_cus[0], w.sw_cus[1] }) EnableWindow(h, m == FuryColours::kCustom);
    for (HWND h : { w.sw_hue[0], w.sw_hue[1], w.sw_cus[0], w.sw_cus[1] }) InvalidateRect(h, nullptr, FALSE);
}

void show_colours(const FuryColours& c)
{
    Window& w = g_w;
    w.col = c;
    set_check(w.col_game, c.mode == FuryColours::kGame);
    set_check(w.col_hue, c.mode == FuryColours::kHue);
    set_check(w.col_custom, c.mode == FuryColours::kCustom);
    double hue = fmod((double)c.hue, 360.0);
    if (hue < 0.0) hue += 360.0;
    SendMessageW(w.hue, TBM_SETPOS, TRUE, (LPARAM)(int)floor(hue + 0.5));
    show_colours_state();
}

// Custom colour i from a colour as a screen shows it (sRGB bytes): taken to
// linear, then only its hue and saturation kept.
void set_custom(int i, COLORREF srgb)
{
    float lin[3];
    const int v[3] = { GetRValue(srgb), GetGValue(srgb), GetBValue(srgb) };
    for (int k = 0; k < 3; k++) {
        const double e = v[k] / 255.0;
        lin[k] = (float)(e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4));
    }
    double h, s, val;
    fury_rgb_hsv(lin, h, s, val);
    if (val <= 0.0) return;   // black has no hue: kept as it was
    g_w.col.h[i] = (float)h;
    g_w.col.s[i] = (float)s;
    show_colours_state();
}

// The Windows colour dialog for custom colour i, from its swatch's colour.
void pick_colour(int i)
{
    static COLORREF custom[16];
    COLORREF hue[2], cus[2];
    swatch_colours(hue, cus);
    CHOOSECOLORW cc{ sizeof cc };
    cc.hwndOwner = g_w.wnd;
    cc.rgbResult = cus[i];
    cc.lpCustColors = custom;
    cc.Flags = CC_RGBINIT | CC_FULLOPEN | CC_ANYCOLOR;
    if (ChooseColorW(&cc)) set_custom(i, cc.rgbResult);
}

void draw_swatch(const DRAWITEMSTRUCT* d)
{
    Window& w = g_w;
    COLORREF hue[2], cus[2];
    swatch_colours(hue, cus);
    const HWND h = d->hwndItem;
    COLORREF c = h == w.sw_hue[0] ? hue[0] : h == w.sw_hue[1] ? hue[1] : h == w.sw_cus[0] ? cus[0] : cus[1];
    if (!IsWindowEnabled(h)) {   // faded toward the window's face
        const COLORREF f = GetSysColor(COLOR_BTNFACE);
        c = RGB((GetRValue(c) + 2 * GetRValue(f)) / 3, (GetGValue(c) + 2 * GetGValue(f)) / 3, (GetBValue(c) + 2 * GetBValue(f)) / 3);
    }
    HBRUSH b = CreateSolidBrush(c);
    FillRect(d->hDC, &d->rcItem, b);
    DeleteObject(b);
    FrameRect(d->hDC, &d->rcItem, GetSysColorBrush(IsWindowEnabled(h) ? COLOR_WINDOWFRAME : COLOR_GRAYTEXT));
}

// ---- the model tree ---------------------------------------------------------------

// The three checkbox states, drawn at the window's DPI: images 1 unchecked,
// 2 checked, 3 mixed (a filled square), in the tree's state list (image 0 is
// "no state image" by the tree's convention). Themed as the window's own
// checkboxes when the theme is there, else the classic frame controls.
void tree_images()
{
    Window& w = g_w;
    typedef HTHEME(WINAPI * OpenForDpi)(HWND, LPCWSTR, UINT);
    static OpenForDpi open_for_dpi = (OpenForDpi)(void*)GetProcAddress(GetModuleHandleW(L"uxtheme.dll"), "OpenThemeDataForDpi");
    HTHEME th = open_for_dpi ? open_for_dpi(w.tree, L"BUTTON", (UINT)w.dpi) : nullptr;
    HDC screen = GetDC(w.tree);
    SIZE glyph{ MulDiv(13, w.dpi, 96), MulDiv(13, w.dpi, 96) };
    if (th) GetThemePartSize(th, screen, BP_CHECKBOX, CBS_UNCHECKEDNORMAL, nullptr, TS_DRAW, &glyph);
    const int sz = (glyph.cx > S(16) ? glyph.cx : S(16)) + 0;
    HIMAGELIST il = ImageList_Create(sz, sz, ILC_COLOR32, 4, 0);
    const COLORREF bg = (COLORREF)SendMessageW(w.tree, TVM_GETBKCOLOR, 0, 0) == (COLORREF)-1
                            ? GetSysColor(COLOR_WINDOW) : (COLORREF)SendMessageW(w.tree, TVM_GETBKCOLOR, 0, 0);
    for (int k = 0; k < 4; k++) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = sz; bi.bmiHeader.biHeight = -sz; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HDC dc = CreateCompatibleDC(screen);
        HGDIOBJ old = SelectObject(dc, bmp);
        RECT all{ 0, 0, sz, sz };
        HBRUSH b = CreateSolidBrush(bg);
        FillRect(dc, &all, b);
        DeleteObject(b);
        if (k) {
            RECT r{ (sz - glyph.cx) / 2, (sz - glyph.cy) / 2, (sz - glyph.cx) / 2 + glyph.cx, (sz - glyph.cy) / 2 + glyph.cy };
            if (th) {
                const int st = k == 1 ? CBS_UNCHECKEDNORMAL : k == 2 ? CBS_CHECKEDNORMAL : CBS_MIXEDNORMAL;
                DrawThemeBackground(th, dc, BP_CHECKBOX, st, &r, nullptr);
            } else {
                DrawFrameControl(dc, &r, DFC_BUTTON, DFCS_BUTTONCHECK | (k == 2 ? DFCS_CHECKED : 0) | DFCS_FLAT);
                if (k == 3) {   // a filled square inside the box
                    const int m = glyph.cx / 4;
                    RECT q{ r.left + m, r.top + m, r.right - m, r.bottom - m };
                    FillRect(dc, &q, GetSysColorBrush(COLOR_WINDOWTEXT));
                }
            }
        }
        GdiFlush();
        for (int i = 0; i < sz * sz; i++) ((uint32_t*)bits)[i] |= 0xFF000000u;   // opaque
        SelectObject(dc, old);
        DeleteDC(dc);
        ImageList_Add(il, bmp, nullptr);
        DeleteObject(bmp);
    }
    ReleaseDC(w.tree, screen);
    if (th) CloseThemeData(th);
    SendMessageW(w.tree, TVM_SETIMAGELIST, TVSIL_STATE, (LPARAM)il);
    if (w.states) ImageList_Destroy(w.states);
    w.states = il;
}

void tree_set_item(int i)
{
    TVITEMW it{};
    it.mask = TVIF_STATE;
    it.hItem = g_w.items[i];
    it.stateMask = TVIS_STATEIMAGEMASK;
    it.state = INDEXTOSTATEIMAGEMASK(g_w.mstate[i] == 1 ? 2 : g_w.mstate[i] == 2 ? 3 : 1);
    SendMessageW(g_w.tree, TVM_SETITEMW, 0, (LPARAM)&it);
}

bool same_path(const std::wstring& a, const std::wstring& b)
{
    return a.size() == b.size() && CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

// A folder with children takes its state from them: all checked, none, or partly.
void tree_fold(int i)
{
    Window& w = g_w;
    const std::vector<int>& c = w.nodes[i].children;
    if (c.empty()) return;
    int on = 0, off = 0;
    for (int k : c) { on += w.mstate[k] == 1; off += w.mstate[k] == 0; }
    w.mstate[i] = on == (int)c.size() ? 1 : off == (int)c.size() ? 0 : 2;
}

// The tree as `sel` checks it (entries that name nothing are skipped).
void tree_show(const std::vector<std::wstring>& sel)
{
    Window& w = g_w;
    const size_t n = w.nodes.size();
    for (size_t i = 0; i < n; i++) {
        bool on = w.nodes[i].parent >= 0 && w.mstate[w.nodes[i].parent] == 1;
        for (const std::wstring& s : sel) on = on || same_path(w.nodes[i].rel, fury_models_norm(s));
        w.mstate[i] = on ? 1 : 0;
    }
    for (size_t i = n; i-- > 0;) tree_fold((int)i);   // children follow their parent in pre-order
    for (size_t i = 0; i < n; i++) tree_set_item((int)i);
}

// What Apply stores: checked nodes, each the highest checked one on its
// branch (a folder for everything under it); partly checked folders by their
// checked children. files: the model files that gives.
std::vector<std::wstring> tree_selection(int* files)
{
    Window& w = g_w;
    std::vector<std::wstring> sel;
    int nf = 0;
    for (size_t i = 0; i < w.nodes.size(); i++) {
        const int p = w.nodes[i].parent;
        if (w.mstate[i] == 1 && !w.nodes[i].folder) nf++;
        if (w.mstate[i] == 1 && (p < 0 || w.mstate[p] != 1)) sel.push_back(w.nodes[i].rel);
    }
    if (files) *files = nf;
    return sel;
}

// A click on node i's checkbox: checked becomes unchecked, unchecked or
// partly becomes checked, for its whole branch; its folders above follow.
void tree_toggle(int i)
{
    Window& w = g_w;
    const int v = w.mstate[i] == 1 ? 0 : 1;
    std::vector<int> todo{ i };
    while (!todo.empty()) {
        const int k = todo.back(); todo.pop_back();
        w.mstate[k] = v;
        tree_set_item(k);
        todo.insert(todo.end(), w.nodes[k].children.begin(), w.nodes[k].children.end());
    }
    for (int p = w.nodes[i].parent; p >= 0; p = w.nodes[p].parent) { tree_fold(p); tree_set_item(p); }
}

int tree_index(HTREEITEM h)
{
    TVITEMW it{};
    it.mask = TVIF_PARAM;
    it.hItem = h;
    if (!h || !SendMessageW(g_w.tree, TVM_GETITEMW, 0, (LPARAM)&it)) return -1;
    return (int)it.lParam;
}

// The tree's items from the model root; the top-level folders expanded.
void tree_build()
{
    Window& w = g_w;
    w.nodes = w.host.model_root.empty() ? std::vector<FuryModelNode>() : fury_models_scan(w.host.model_root);
    w.items.assign(w.nodes.size(), nullptr);
    w.mstate.assign(w.nodes.size(), 0);
    for (size_t i = 0; i < w.nodes.size(); i++) {
        TVINSERTSTRUCTW is{};
        is.hParent = w.nodes[i].parent >= 0 ? w.items[w.nodes[i].parent] : TVI_ROOT;
        is.hInsertAfter = TVI_LAST;
        is.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_STATE;
        is.item.pszText = (LPWSTR)w.nodes[i].name.c_str();
        is.item.lParam = (LPARAM)i;
        is.item.stateMask = TVIS_STATEIMAGEMASK;
        is.item.state = INDEXTOSTATEIMAGEMASK(1);
        w.items[i] = (HTREEITEM)SendMessageW(w.tree, TVM_INSERTITEMW, 0, (LPARAM)&is);
    }
    for (size_t i = 0; i < w.nodes.size(); i++)
        if (w.nodes[i].parent < 0 && w.nodes[i].folder) SendMessageW(w.tree, TVM_EXPAND, TVE_EXPAND, (LPARAM)w.items[i]);
}

void set_status(const std::wstring& s) { SetWindowTextW(g_w.status, s.c_str()); }

// A click at `pt` (tree client coordinates): on an item's checkbox, it toggles
// and the item is selected; true then.
bool tree_click(POINT pt)
{
    TVHITTESTINFO hit{};
    hit.pt = pt;
    SendMessageW(g_w.tree, TVM_HITTEST, 0, (LPARAM)&hit);
    if (!hit.hItem || !(hit.flags & TVHT_ONITEMSTATEICON)) return false;
    const int i = tree_index(hit.hItem);
    if (i >= 0) tree_toggle(i);
    SendMessageW(g_w.tree, TVM_SELECTITEM, TVGN_CARET, (LPARAM)hit.hItem);
    return true;
}

const UINT WM_TREE_CLICK = WM_APP + 10;
const UINT WM_TEST_PICK = WM_APP + 11;   // settings_actions' pick: wp the colour (0, 1), lp the COLORREF
const UINT WM_HOST_STATUS = WM_APP + 12;   // settings_set_status: g_host_status to the status line

// settings_set_status's line, from the host's thread (under g_host_status_lock).
SRWLOCK g_host_status_lock = SRWLOCK_INIT;
std::wstring g_host_status;

void create_controls()
{
    Window& w = g_w;
    w.groups[0] = add(0, L"BUTTON", L"Display", BS_GROUPBOX, -1);
    w.res_label = add(3, L"STATIC", L"Resolution:", SS_LEFT, -1);
    w.res_combo = add(8, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP | WS_GROUP, IDC_RES);
    {
        auto add_res = [&](const std::wstring& label, int tag) {
            const LRESULT i = SendMessageW(w.res_combo, CB_ADDSTRING, 0, (LPARAM)label.c_str());
            if (i != CB_ERR && i != CB_ERRSPACE) SendMessageW(w.res_combo, CB_SETITEMDATA, (WPARAM)i, (LPARAM)tag);
        };
        const uint32_t aw = w.host.has_1080 && w.host.auto_w ? w.host.auto_w : 1280;
        const uint32_t ah = w.host.has_1080 && w.host.auto_h ? w.host.auto_h : 720;
        add_res(L"Auto \x2014 Match (" + std::to_wstring(aw) + L"\x00D7" + std::to_wstring(ah) + L")", 0);
        add_res(L"720p (1280\x00D7" L"720, 2\x00D7 MSAA)", 720);
        if (w.host.has_1080) {
            add_res(L"1080p (1920\x00D7" L"1080)", 1080);
            add_res(L"1440p (2560\x00D7" L"1440)", 1440);
            add_res(L"4K (3840\x00D7" L"2160)", 2160);
            add_res(L"5K (5120\x00D7" L"2880)", 2880);
        }
    }
    {
        const std::wstring rh = !w.host.res_hint.empty() ? w.host.res_hint
                              : w.host.has_1080 ? L"Auto matches your monitor; pick another preset to trade sharpness and GPU load."
                                                : L"1080p data not found: playing 720p (2\x00D7 MSAA).";
        w.res_hint = add_hint(rh.c_str());
    }
    w.glitch = add_check(L"Glitch effect", IDC_GLITCH);
    w.glitch_hint = add_hint(L"The backdrop's sub-effect passes, as the game draws them.");
    w.run = add_check(L"Start with Windows", IDC_RUN);
    static const wchar_t* const names[4] = { L"Music reaction", L"Particles", L"Camera and paths", L"Post effects" };
    for (int g = 0; g < 4; g++) {
        w.groups[1 + g] = add(0, L"BUTTON", names[g], BS_GROUPBOX, -1);
        for (int i = 0; i < kNumFx; i++) {
            if (kFx[i].group != g) continue;
            const int k = key_index(kFx[i].key);
            w.fx_box[k] = add_check(kFx[i].label, IDC_FX + k);
            if (kFx[i].hint) w.fx_hint[k] = add_hint(kFx[i].hint);
        }
        if (g == G_MUSIC) {
            w.slider_label = add(3, L"STATIC", L"PC audio response:", SS_LEFT, -1);
            w.slider = add(4, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP | WS_GROUP, IDC_SLIDER);
            SendMessageW(w.slider, TBM_SETRANGE, FALSE, MAKELPARAM(10, 40));
            SendMessageW(w.slider, TBM_SETTICFREQ, 5, 0);
            SendMessageW(w.slider, TBM_SETLINESIZE, 0, 1);
            SendMessageW(w.slider, TBM_SETPAGESIZE, 0, 5);
            w.slider_val = add(3, L"STATIC", L"2.0", SS_LEFT, IDC_SLIDER_VAL);
            w.slider_hint = add_hint(L"PC audio only. 1.0 is the game's response; higher calms dense music.");
            w.source = add(2, L"STATIC", L"", SS_LEFT | SS_NOPREFIX, IDC_SOURCE);
        }
        if (g == G_POST)
            w.post_note = add_hint(L"Glow halo, smear band, scanlines and bloom: Apply rebuilds the scene (a short pause).");
    }
    // The third column: the models, then the colours (coming next: no behaviour).
    w.groups[5] = add(0, L"BUTTON", L"Models", BS_GROUPBOX, -1);
    w.tree = add(7, WC_TREEVIEWW, L"", WS_BORDER | WS_TABSTOP | WS_GROUP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT |
                                       TVS_SHOWSELALWAYS | TVS_DISABLEDRAGDROP, IDC_TREE);
    SetWindowTheme(w.tree, L"Explorer", nullptr);
    SendMessageW(w.tree, TVM_SETEXTENDEDSTYLE, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);
    w.preview = add(5, L"BUTTON", L"Preview", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP | WS_DISABLED, IDC_PREVIEW);
    w.open_folder = add(5, L"BUTTON", L"Open folder", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP, IDC_OPENFOLDER);
    w.models_hint = add_hint(L"convert_model saves to models\\User.");
    w.hold_label = add(3, L"STATIC", L"Keep each model for at least:", SS_LEFT, -1);
    w.hold = add(4, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP | WS_GROUP, IDC_HOLD);
    SendMessageW(w.hold, TBM_SETRANGE, FALSE, MAKELPARAM(0, kNumHold - 1));
    SendMessageW(w.hold, TBM_SETLINESIZE, 0, 1);
    SendMessageW(w.hold, TBM_SETPAGESIZE, 0, 2);
    w.hold_val = add(3, L"STATIC", L"game", SS_LEFT, -1);
    w.wait_label = add(3, L"STATIC", L"Wait between morphs at least:", SS_LEFT, -1);
    w.wait = add(4, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP | WS_GROUP, IDC_MORPH_WAIT);
    SendMessageW(w.wait, TBM_SETRANGE, FALSE, MAKELPARAM(0, kNumWait - 1));
    SendMessageW(w.wait, TBM_SETLINESIZE, 0, 1);
    SendMessageW(w.wait, TBM_SETPAGESIZE, 0, 2);
    w.wait_val = add(3, L"STATIC", L"game", SS_LEFT, -1);
    // fury_logic --hold-stats, 19 ships, 10 h: mean 21.5 s, median 18 s, 9 to 84 s;
    // unforced kinds, 2 h x 2 seeds: 77% of the time in morph shots
    w.hold_hint = add_hint(L"The game changes the model about every 20 s (9 s to 1.5 min) and morphs 3/4 of the time.");
    w.groups[6] = add(0, L"BUTTON", L"Colours", BS_GROUPBOX, -1);
    w.col_game = add(1, L"BUTTON", L"Game colours", BS_AUTORADIOBUTTON | WS_TABSTOP | WS_GROUP, IDC_COL_GAME);
    w.col_hue = add(1, L"BUTTON", L"Hue shift", BS_AUTORADIOBUTTON, IDC_COL_HUE);
    w.col_custom = add(1, L"BUTTON", L"Custom colours", BS_AUTORADIOBUTTON, IDC_COL_CUSTOM);
    w.hue = add(4, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP | WS_GROUP, IDC_HUE);
    SendMessageW(w.hue, TBM_SETRANGE, FALSE, MAKELPARAM(0, 360));
    SendMessageW(w.hue, TBM_SETTICFREQ, 30, 0);
    SendMessageW(w.hue, TBM_SETLINESIZE, 0, 1);
    SendMessageW(w.hue, TBM_SETPAGESIZE, 0, 15);
    w.hue_val = add(3, L"STATIC", L"0\x00B0", SS_LEFT, IDC_HUE_VAL);
    w.sw_hue[0] = add(3, L"STATIC", L"", SS_OWNERDRAW, IDC_SW_HUE_P);
    w.sw_hue[1] = add(3, L"STATIC", L"", SS_OWNERDRAW, IDC_SW_HUE_R);
    w.sw_cus[0] = add(3, L"STATIC", L"", SS_OWNERDRAW, IDC_SW_P);
    w.pick[0] = add(5, L"BUTTON", L"Particles...", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP, IDC_PICK_P);
    w.sw_cus[1] = add(3, L"STATIC", L"", SS_OWNERDRAW, IDC_SW_R);
    w.pick[1] = add(5, L"BUTTON", L"Ramp...", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP, IDC_PICK_R);
    w.colours_hint = add_hint(L"Particles, ramp. The brightness stays the game's.");
    w.status = add(3, L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, IDC_STATUS);
    w.bdefault = add(5, L"BUTTON", L"Default", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP, IDC_DEFAULT);
    w.bsave = add(5, L"BUTTON", L"Save", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP, IDC_SAVE);
    w.bapply = add(5, L"BUTTON", L"Apply", BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP, IDC_APPLY);
}

void show_view(const SettingsView& v)
{
    Window& w = g_w;
    select_res(w.host.has_1080 ? v.res : (v.res == 720 ? 720 : 0));
    set_check(w.glitch, v.glitch);
    for (int i = 0; i < kNumFx; i++) {
        const int k = key_index(kFx[i].key);
        set_check(w.fx_box[k], v.fx.get(kFx[i].key));
    }
    int p = (int)(v.pc_response * 10.0f + 0.5f);
    p = p < 10 ? 10 : p > 40 ? 40 : p;
    SendMessageW(w.slider, TBM_SETPOS, TRUE, p);
    show_slider_value();
    tree_show(v.models);
    SendMessageW(w.hold, TBM_SETPOS, TRUE, hold_step(v.hold_seconds));
    show_hold_value();
    SendMessageW(w.wait, TBM_SETPOS, TRUE, wait_step(v.morph_wait_seconds));
    show_wait_value();
    show_colours(v.fx.colours);
}

SettingsView read_view()
{
    Window& w = g_w;
    SettingsView v = w.applied;
    v.res = selected_res();
    v.glitch = checked(w.glitch);
    for (int i = 0; i < kNumFx; i++) v.fx.set(kFx[i].key, checked(w.fx_box[key_index(kFx[i].key)]));
    v.fx.glitch = v.glitch;
    v.fx.colours = read_colours();
    v.pc_response = (float)SendMessageW(w.slider, TBM_GETPOS, 0, 0) / 10.0f;
    v.music = w.music;
    int files = 0;
    const std::vector<std::wstring> sel = tree_selection(&files);
    if (files > 0) v.models = sel;   // nothing checked: the applied set (apply says so)
    {
        const int i = (int)SendMessageW(w.hold, TBM_GETPOS, 0, 0);
        v.hold_seconds = (float)kHoldSteps[i < 0 ? 0 : i >= kNumHold ? kNumHold - 1 : i];
    }
    v.morph_wait_seconds = (float)wait_seconds();
    return v;
}

// The game's 1:1 defaults, shown, not applied (Apply or Save does that):
//   every [effects] key on and the glitch on (the game draws them all);
//   the music source the menu theme when its table is there, else none
//     (the program's own default without the table);
//   pc_response 2.0, the program's default (it does not touch the game's
//     own source, the menu theme: PC audio only);
//   the models: Fury checked (the game's 19 ships), nothing else;
//   the colours: Game colours (the hue and the custom pair kept for a later
//     choice of their mode).
// Left as they are, not being the game's behaviour: the resolution, the
// pause options (the tray's) and Start with Windows.
void show_defaults()
{
    SettingsView d = read_view();
    const FuryColours keep = d.fx.colours;
    d.fx = FuryEffects();
    d.fx.colours = keep;
    d.fx.colours.mode = FuryColours::kGame;
    d.glitch = true;
    d.pc_response = 2.0f;
    d.models = fury_models_default();
    d.hold_seconds = 0.0f;
    d.morph_wait_seconds = 0.0f;
    show_view(d);
    g_w.music = g_w.host.has_theme ? 0 : 2;
    show_source(g_w.music != g_w.applied.music);
    set_status(L"");
}

void apply()
{
    Window& w = g_w;
    const SettingsView v = read_view();
    const bool music_changed = w.music != w.applied.music;
    int files = 0;
    tree_selection(&files);
    if (w.host.apply) w.host.apply(v, music_changed);
    w.applied = v;
    if (files == 0) {   // nothing checked: the previous set stays, shown again
        tree_show(v.models);
        set_status(L"No model checked: the previous models are kept.");
    } else {
        set_status(L"Applied: " + std::to_wstring(files) + (files == 1 ? L" model." : L" models."));
    }
    const bool want = checked(w.run);
    const std::wstring stored = run_stored();
    const bool old = !run_stored(run_old_name()).empty();   // the pre-rename value: replaced or removed
    if (want ? stored != run_command() || old : !stored.empty() || old) settings_set_run(want);
    w.run_on = settings_run_enabled();
    set_check(w.run, w.run_on);
    show_source(false);
}

void make_font()
{
    Window& w = g_w;
    if (w.font) DeleteObject(w.font);
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof ncm;
    if (!SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, (UINT)w.dpi)) {
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
        ncm.lfMessageFont.lfHeight = MulDiv(ncm.lfMessageFont.lfHeight, w.dpi, (int)GetDpiForSystem());
    }
    w.font = CreateFontIndirectW(&ncm.lfMessageFont);
    for (const Window::Ctl& c : w.ctls) SendMessageW(c.h, WM_SETFONT, (WPARAM)w.font, FALSE);
}

// The height `text` takes at width `width` in the window's font.
int text_height(HWND h, int width)
{
    wchar_t t[512];
    GetWindowTextW(h, t, 512);
    HDC dc = GetDC(g_w.wnd);
    HGDIOBJ old = SelectObject(dc, g_w.font);
    RECT r{ 0, 0, width, 0 };
    DrawTextW(dc, t, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, old);
    ReleaseDC(g_w.wnd, dc);
    return r.bottom;
}

int text_width(HWND h)
{
    wchar_t t[512];
    GetWindowTextW(h, t, 512);
    HDC dc = GetDC(g_w.wnd);
    HGDIOBJ old = SelectObject(dc, g_w.font);
    SIZE s{};
    GetTextExtentPoint32W(dc, t, (int)wcslen(t), &s);
    SelectObject(dc, old);
    ReleaseDC(g_w.wnd, dc);
    return s.cx;
}

// Positions every control for the window's DPI; sizes the window to them.
void layout()
{
    Window& w = g_w;
    make_font();
    TEXTMETRICW tm{};
    {
        HDC dc = GetDC(w.wnd);
        HGDIOBJ old = SelectObject(dc, w.font);
        GetTextMetricsW(dc, &tm);
        SelectObject(dc, old);
        ReleaseDC(w.wnd, dc);
    }
    const int line = tm.tmHeight;                     // one line of text
    const int row = line + S(8);                      // a checkbox row
    const int margin = S(12), gap = S(12), pad = S(12);
    const int colw = S(320);
    const int inner = colw - 2 * pad;
    const int head = line + S(6);                     // a group's caption to its first row
    auto put = [](HWND h, int x, int y, int cw, int ch) { MoveWindow(h, x, y, cw, ch, FALSE); };
    auto hint = [&](HWND h, int x, int& y) {
        const int hh = text_height(h, inner - S(18));
        put(h, x + S(18), y - S(2), inner - S(18), hh);
        y += hh + S(4);
    };
    auto group = [&](HWND g, int x, int y0, int y1) { put(g, x, y0, colw, y1 - y0); };
    auto fx_rows = [&](int grp, int x, int& y) {
        for (int i = 0; i < kNumFx; i++) {
            if (kFx[i].group != grp) continue;
            const int k = key_index(kFx[i].key);
            put(w.fx_box[k], x + pad, y, inner, line + S(4));
            y += row;
            if (w.fx_hint[k]) hint(w.fx_hint[k], x + pad, y);
        }
    };

    // Left column: display, music reaction, particles.
    int x = margin, y = margin;
    int y0 = y;
    y += head;
    const int lw = text_width(w.res_label) + S(8);
    const int combo_h = line + S(8);
    put(w.res_label, x + pad, y + S(4), lw, line);
    put(w.res_combo, x + pad + lw, y, inner - lw, S(200));
    y += combo_h + S(6);
    {
        const int rhh = text_height(w.res_hint, inner);
        put(w.res_hint, x + pad, y - S(2), inner, rhh);
        y += rhh + S(4);
    }
    put(w.glitch, x + pad, y, inner, line + S(4));
    y += row;
    hint(w.glitch_hint, x + pad, y);
    put(w.run, x + pad, y, inner, line + S(4));
    y += row + S(4);
    group(w.groups[0], x, y0, y);
    y += gap;

    y0 = y;
    y += head;
    fx_rows(G_MUSIC, x, y);
    const int sl = text_width(w.slider_label) + S(8);
    put(w.slider_label, x + pad, y + S(6), sl, line);
    put(w.slider, x + pad + sl, y, inner - sl - S(36), line + S(16));
    put(w.slider_val, x + pad + inner - S(30), y + S(6), S(30), line);
    y += line + S(20);
    {
        const int hh = text_height(w.slider_hint, inner);
        put(w.slider_hint, x + pad, y, inner, hh);
        y += hh + S(6);
        const int sh = text_height(w.source, inner);
        put(w.source, x + pad, y, inner, sh);
        y += sh + S(8);
    }
    group(w.groups[1], x, y0, y);
    y += gap;

    y0 = y;
    y += head;
    fx_rows(G_PARTICLES, x, y);
    y += S(4);
    group(w.groups[2], x, y0, y);
    int left_end = y;

    // Right column: camera and paths, post effects.
    x = margin + colw + gap; y = margin;
    y0 = y;
    y += head;
    fx_rows(G_CAMERA, x, y);
    y += S(4);
    group(w.groups[3], x, y0, y);
    y += gap;
    y0 = y;
    y += head;
    fx_rows(G_POST, x, y);
    {
        const int hh = text_height(w.post_note, inner);
        put(w.post_note, x + pad, y + S(2), inner, hh);
        y += hh + S(10);
    }
    group(w.groups[4], x, y0, y);
    int right_end = y;

    // Third column: the models (the tree takes what the other two columns'
    // height leaves, at least ten rows; it scrolls), then the colours.
    const int bw = S(88), bh = line + S(12);
    x = margin + 2 * (colw + gap);
    int end = left_end > right_end ? left_end : right_end;
    // The colours: the three choices on one row; the hue slider, its value
    // and the two swatches; the custom swatches and their buttons; the hint.
    const int slider_h = line + S(16), sw = line + S(2);
    const int col_hint_h = text_height(w.colours_hint, inner);
    const int colours_h = head + row + S(2) + slider_h + S(6) + bh + S(8) + col_hint_h + S(10);
    // The tree's rows: as high as the text or the checkbox image, whichever is more.
    tree_images();
    int img = 0, img_h = 0;
    ImageList_GetIconSize(w.states, &img, &img_h);
    const int ih = (line + S(4) > img_h + S(2) ? line + S(4) : img_h + S(2));
    SendMessageW(w.tree, TVM_SETITEMHEIGHT, (WPARAM)ih, 0);
    SendMessageW(w.tree, TVM_SETINDENT, (WPARAM)S(19), 0);
    const int hh = text_height(w.models_hint, inner);
    const int hold_hh = text_height(w.hold_hint, inner);
    // the button row and the hint under the tree, then the hold and the
    // morph wait (label, slider each), their hint
    const int slider_row = line + S(4) + line + S(16) + S(2);
    const int foot = S(8) + bh + S(6) + hh + S(10) + 2 * slider_row + hold_hh + S(10);
    int tree_h = end - gap - colours_h - margin - head - foot;
    const int min_tree = 10 * ih + S(4);
    if (tree_h < min_tree) { end += min_tree - tree_h; tree_h = min_tree; }
    y0 = margin;
    y = y0 + head;
    put(w.tree, x + pad, y, inner, tree_h);
    y += tree_h + S(8);
    put(w.preview, x + pad, y, bw, bh);
    put(w.open_folder, x + pad + bw + S(8), y, bw, bh);
    y += bh + S(6);
    put(w.models_hint, x + pad, y, inner, hh);
    y += hh + S(10);
    put(w.hold_label, x + pad, y, inner - S(80), line);
    put(w.hold_val, x + pad + inner - S(76), y, S(76), line);
    y += line + S(4);
    put(w.hold, x + pad, y, inner, line + S(16));
    y += line + S(16) + S(2);
    put(w.wait_label, x + pad, y, inner - S(80), line);
    put(w.wait_val, x + pad + inner - S(76), y, S(76), line);
    y += line + S(4);
    put(w.wait, x + pad, y, inner, line + S(16));
    y += line + S(16) + S(2);
    put(w.hold_hint, x + pad, y, inner, hold_hh);
    y += hold_hh + S(10);
    group(w.groups[5], x, y0, y);
    y += gap;
    put(w.groups[6], x, y, colw, colours_h);
    {
        int cy = y + head, cx = x + pad;
        // the choices, each as wide as its text plus the button, spread over the row
        const int rw[3] = { text_width(w.col_game) + S(24), text_width(w.col_hue) + S(24), text_width(w.col_custom) + S(24) };
        const int spare = inner - rw[0] - rw[1] - rw[2];
        const int g2 = spare > 0 ? spare / 2 : 0;
        put(w.col_game, cx, cy, rw[0], line + S(4));
        put(w.col_hue, cx + rw[0] + g2, cy, rw[1], line + S(4));
        put(w.col_custom, cx + rw[0] + rw[1] + 2 * g2, cy, rw[2], line + S(4));
        cy += row + S(2);
        // hue: slider, value, the two swatches at the right
        const int vw = S(40);
        const int sx = cx + inner - 2 * sw - S(4);
        put(w.sw_hue[0], sx, cy + (slider_h - sw) / 2, sw, sw);
        put(w.sw_hue[1], sx + sw + S(4), cy + (slider_h - sw) / 2, sw, sw);
        put(w.hue_val, sx - vw - S(4), cy + S(6), vw, line);
        put(w.hue, cx, cy, sx - vw - S(8) - cx, slider_h);
        cy += slider_h + S(6);
        // custom: a swatch and its button, twice
        const int pw = (inner - 2 * sw - 3 * S(6)) / 2;
        put(w.sw_cus[0], cx, cy + (bh - sw) / 2, sw, sw);
        put(w.pick[0], cx + sw + S(6), cy, pw, bh);
        put(w.sw_cus[1], cx + sw + pw + 2 * S(6), cy + (bh - sw) / 2, sw, sw);
        put(w.pick[1], cx + 2 * sw + pw + 3 * S(6), cy, pw, bh);
        cy += bh + S(8);
        put(w.colours_hint, cx, cy - S(2), inner, col_hint_h);
    }
    y += colours_h;
    if (y > end) end = y;
    y = end + gap;

    // The buttons: Default on the left, Save and Apply on the right; the
    // status line between.
    const int width = 3 * colw + 2 * gap;
    put(w.bdefault, margin, y, bw, bh);
    put(w.bapply, margin + width - bw, y, bw, bh);
    put(w.bsave, margin + width - 2 * bw - S(8), y, bw, bh);
    put(w.status, margin + bw + S(12), y + (bh - line) / 2, width - 3 * bw - S(32), line);
    y += bh + margin;

    RECT r{ 0, 0, margin + width + margin, y };
    AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongPtrW(w.wnd, GWL_STYLE), FALSE,
                             (DWORD)GetWindowLongPtrW(w.wnd, GWL_EXSTYLE), (UINT)w.dpi);
    SetWindowPos(w.wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(w.wnd, nullptr, TRUE);
}

// ---- the preview ------------------------------------------------------------------

std::wstring g_last_preview;   // the last preview's command line (settings_actions' lastpreview)

// The tree's selected item (the name clicked, not its checkbox) when it is a
// model file; -1 otherwise.
int selected_model()
{
    const int i = tree_index((HTREEITEM)SendMessageW(g_w.tree, TVM_GETNEXTITEM, TVGN_CARET, 0));
    return i >= 0 && !g_w.nodes[i].folder ? i : -1;
}

void update_preview_button() { EnableWindow(g_w.preview, selected_model() >= 0 ? TRUE : FALSE); }

// furia-lwp.exe --preview <file>: a process of its own (it closes a
// preview already open), reading settings.ini as applied (the wallpaper's
// file: inherited as FURY_SETTINGS_INI, wallpaper_main.cpp); nothing of this
// window's unapplied state is passed.
void start_preview(int i)
{
    Window& w = g_w;
    if (i < 0 || w.host.model_root.empty()) return;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring file = w.nodes[i].rel;
    for (wchar_t& c : file) if (c == L'/') c = L'\\';
    file = w.host.model_root + L"\\" + file;
    std::wstring cmd = std::wstring(L"\"") + exe + L"\" --preview \"" + file + L"\"";
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        g_last_preview = cmd;
        set_status(L"Preview: " + w.nodes[i].name);
    } else {
        g_last_preview = L"(failed) " + cmd;
        set_status(L"The preview could not be started.");
    }
}

bool is_hint(HWND h)
{
    if (h == g_w.res_hint || h == g_w.glitch_hint || h == g_w.slider_hint || h == g_w.source || h == g_w.post_note || h == g_w.models_hint ||
        h == g_w.hold_hint || h == g_w.colours_hint)
        return true;
    for (HWND x : g_w.fx_hint) if (x && x == h) return true;
    return false;
}

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    Window& w = g_w;
    switch (msg) {
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == IDCANCEL) { DestroyWindow(h); return 0; }   // Esc: as the X, nothing applied
        if (id == IDOK) {   // Enter: the focused push button, if any
            HWND f = GetFocus();
            if (f == w.bdefault || f == w.bsave || f == w.bapply) SendMessageW(f, BM_CLICK, 0, 0);
            return 0;
        }
        if (id == IDC_DEFAULT) show_defaults();
        else if (id == IDC_APPLY) apply();
        else if (id == IDC_SAVE) { apply(); DestroyWindow(h); }
        else if (id == IDC_OPENFOLDER && !w.host.model_root.empty())
            ShellExecuteW(h, L"open", w.host.model_root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        else if (id == IDC_PREVIEW) start_preview(selected_model());
        else if (id == IDC_COL_GAME || id == IDC_COL_HUE || id == IDC_COL_CUSTOM) show_colours_state();
        else if (id == IDC_PICK_P || id == IDC_PICK_R) pick_colour(id == IDC_PICK_R);
        return 0;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT* d = (const DRAWITEMSTRUCT*)lp;
        if (d->CtlType == ODT_STATIC) { draw_swatch(d); return TRUE; }
        break;
    }
    case WM_TEST_PICK: set_custom((int)wp, (COLORREF)lp); return 0;
    case WM_HOST_STATUS: {
        AcquireSRWLockExclusive(&g_host_status_lock);
        const std::wstring t = g_host_status;
        ReleaseSRWLockExclusive(&g_host_status_lock);
        set_status(t);
        return 0;
    }
    case WM_TREE_CLICK: {   // settings_actions' tree: a click at (x, y) in the tree
        const POINT pt{ (int)(short)LOWORD(lp), (int)(short)HIWORD(lp) };
        return tree_click(pt) ? 1 : 0;
    }
    case WM_NOTIFY: {
        const NMHDR* n = (const NMHDR*)lp;
        if (n->hwndFrom != w.tree) break;
        if (n->code == NM_CLICK) {   // a click on a checkbox (the state image) toggles it
            const DWORD pos = GetMessagePos();
            POINT pt{ (short)LOWORD(pos), (short)HIWORD(pos) };
            ScreenToClient(w.tree, &pt);
            return tree_click(pt) ? 1 : 0;
        } else if (n->code == NM_DBLCLK) {
            // On a model's name: its preview. On a checkbox: the second
            // click of the pair toggles again (the tree sends no NM_CLICK
            // for it), so a quick double click is two clicks.
            const DWORD pos = GetMessagePos();
            TVHITTESTINFO hit{};
            hit.pt = { (short)LOWORD(pos), (short)HIWORD(pos) };
            ScreenToClient(w.tree, &hit.pt);
            SendMessageW(w.tree, TVM_HITTEST, 0, (LPARAM)&hit);
            if (hit.hItem && (hit.flags & TVHT_ONITEMSTATEICON)) return tree_click(hit.pt) ? 1 : 0;
            const int i = tree_index(hit.hItem);
            if (i >= 0 && !w.nodes[i].folder && (hit.flags & (TVHT_ONITEMLABEL | TVHT_ONITEMICON))) { start_preview(i); return 1; }
            return 0;
        } else if (n->code == TVN_SELCHANGEDW) {
            update_preview_button();
            return 0;
        } else if (n->code == TVN_KEYDOWN && ((const NMTVKEYDOWN*)lp)->wVKey == VK_SPACE) {   // Space toggles the selected item
            const int i = tree_index((HTREEITEM)SendMessageW(w.tree, TVM_GETNEXTITEM, TVGN_CARET, 0));
            if (i >= 0) tree_toggle(i);
            return 1;   // not to the incremental search
        }
        return 0;
    }
    case WM_HSCROLL:
        if ((HWND)lp == w.slider) show_slider_value();
        if ((HWND)lp == w.hold) show_hold_value();
        if ((HWND)lp == w.wait) show_wait_value();
        if ((HWND)lp == w.hue) show_colours_state();
        return 0;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
        if (is_hint((HWND)lp)) SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }
    case WM_DPICHANGED: {
        if (g_dpi_override) return 0;
        w.dpi = HIWORD(wp);
        const RECT* s = (const RECT*)lp;
        SetWindowPos(h, nullptr, s->left, s->top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;   // the X: nothing applied
    case WM_DESTROY:
        if (w.font) { DeleteObject(w.font); w.font = nullptr; }
        if (w.tree) SendMessageW(w.tree, TVM_SETIMAGELIST, TVSIL_STATE, 0);
        if (w.states) { ImageList_Destroy(w.states); w.states = nullptr; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

DWORD WINAPI thread_proc(void*)
{
    Window& w = g_w;
    INITCOMMONCONTROLSEX icc{ sizeof icc, ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_TREEVIEW_CLASSES };
    InitCommonControlsEx(&icc);
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"FURIA-LWP.Settings";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);
    // Centred on the work area of the monitor the cursor is on.
    POINT pt; GetCursorPos(&pt);
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    w.wnd = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_CONTROLPARENT, wc.lpszClassName, L"FURIA-LWP settings", style,
                            mi.rcWork.left + 40, mi.rcWork.top + 40, 400, 300, nullptr, nullptr, inst, nullptr);
    if (!w.wnd) { g_open = false; SetEvent(g_ready); return 1; }
    w.dpi = g_dpi_override ? g_dpi_override : (int)GetDpiForWindow(w.wnd);
    create_controls();
    tree_build();
    if (w.nodes.empty()) {
        EnableWindow(w.open_folder, w.host.model_root.empty() ? FALSE : TRUE);
        set_status(w.host.model_root.empty() ? L"No models folder found." : L"No models in " + w.host.model_root + L".");
    }
    if (!w.host.status.empty()) set_status(w.host.status);
    if (!w.host.has_fx) { EnableWindow(w.glitch, FALSE); EnableWindow(w.glitch_hint, FALSE); }
    w.applied = w.host.current ? w.host.current() : SettingsView();
    w.music = w.applied.music;
    w.run_on = settings_run_enabled();
    show_view(w.applied);
    set_check(w.run, w.run_on);
    show_source(false);
    layout();
    if (!w.items.empty()) SendMessageW(w.tree, TVM_SELECTITEM, TVGN_FIRSTVISIBLE, (LPARAM)w.items[0]);   // from the top
    RECT r; GetWindowRect(w.wnd, &r);
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    SetWindowPos(w.wnd, nullptr, mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2,
                 mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(w.wnd, SW_SHOW);
    SetForegroundWindow(w.wnd);
    SetFocus(w.res_combo);
    SetEvent(g_ready);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(w.wnd, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
    w.wnd = nullptr;
    w.ctls.clear();
    UnregisterClassW(wc.lpszClassName, inst);
    g_open = false;
    return 0;
}

}   // namespace

void settings_set_dpi_override(int dpi) { g_dpi_override = dpi; }

bool settings_is_open() { return g_open; }

void settings_set_status(const std::wstring& text)
{
    AcquireSRWLockExclusive(&g_host_status_lock);
    g_host_status = text;
    ReleaseSRWLockExclusive(&g_host_status_lock);
    // Posted: shown after whatever the window's thread is handling now (an
    // Apply's own status line comes first).
    if (g_open && g_w.wnd) PostMessageW(g_w.wnd, WM_HOST_STATUS, 0, 0);
}

void settings_open(const SettingsHost& host)
{
    if (g_open) {   // one window: bring it forward
        HWND h = g_w.wnd;
        if (h) {
            if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
            SetForegroundWindow(h);
        }
        return;
    }
    if (g_thread) { WaitForSingleObject(g_thread, 2000); CloseHandle(g_thread); g_thread = nullptr; }
    g_w = Window();
    g_w.host = host;
    g_open = true;
    if (!g_ready) g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(g_ready);
    g_thread = CreateThread(nullptr, 0, thread_proc, nullptr, 0, nullptr);
    if (!g_thread) g_open = false;
}

void settings_close()
{
    if (g_open && g_w.wnd) PostMessageW(g_w.wnd, WM_CLOSE, 0, 0);
    if (g_thread) { WaitForSingleObject(g_thread, 5000); CloseHandle(g_thread); g_thread = nullptr; }
}

// ---- tests --------------------------------------------------------------------

// A PNG of top-down BGRA rows: RGB, stored (uncompressed) deflate blocks.
static bool write_png(const std::wstring& path, int w, int h, const uint8_t* bgra);
bool settings_write_png(const std::wstring& path, int w, int h, const uint8_t* bgra) { return write_png(path, w, h, bgra); }
static bool write_png(const std::wstring& path, int w, int h, const uint8_t* bgra)
{
    static uint32_t crc_table[256];
    if (!crc_table[1])
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[n] = c;
        }
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * (w * 3 + 1));
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        const uint8_t* p = bgra + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) { raw.push_back(p[4 * x + 2]); raw.push_back(p[4 * x + 1]); raw.push_back(p[4 * x]); }
    }
    std::vector<uint8_t> z = { 0x78, 0x01 };
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    for (size_t at = 0; at < raw.size() || at == 0;) {
        const size_t n = raw.size() - at > 65535 ? 65535 : raw.size() - at;
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
        at += n;
        if (!n) break;
    }
    const uint32_t adler = b << 16 | a;
    for (int s = 24; s >= 0; s -= 8) z.push_back((uint8_t)(adler >> s));
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    auto be = [&](uint32_t v) { uint8_t q[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; fwrite(q, 1, 4, f); };
    auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
        be((uint32_t)data.size());
        uint32_t c = 0xFFFFFFFFu;
        for (int i = 0; i < 4; i++) c = crc_table[(c ^ (uint8_t)type[i]) & 0xFF] ^ (c >> 8);
        for (uint8_t d : data) c = crc_table[(c ^ d) & 0xFF] ^ (c >> 8);
        fwrite(type, 1, 4, f);
        if (!data.empty()) fwrite(data.data(), 1, data.size(), f);
        be(c ^ 0xFFFFFFFFu);
    };
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ihdr = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                                  (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0 };
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    const bool ok = !ferror(f);
    fclose(f);
    return ok;
}

static bool capture(const std::wstring& png, std::string& err)
{
    HWND h = g_w.wnd;
    if (!h) { err = "no settings window"; return false; }
    RECT r; GetWindowRect(h, &r);
    const int w = r.right - r.left, ht = r.bottom - r.top;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -ht; bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(dc, bmp);
    const bool printed = PrintWindow(h, dc, PW_RENDERFULLCONTENT) != 0;
    GdiFlush();
    bool ok = printed && write_png(png, w, ht, (const uint8_t*)bits);
    if (!printed) err = "PrintWindow failed";
    else if (!ok) err = "cannot write the PNG";
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    return ok;
}

static bool wait_open()
{
    for (int i = 0; i < 100 && !g_ready; i++) Sleep(10);
    if (!g_ready || WaitForSingleObject(g_ready, 10000) != WAIT_OBJECT_0) return false;
    Sleep(400);   // painted
    return g_w.wnd != nullptr;
}

bool settings_shot(const SettingsHost& host, const std::wstring& png, int dpi, std::string& err)
{
    settings_set_dpi_override(dpi);
    settings_open(host);
    if (!wait_open()) { err = "the settings window did not open"; return false; }
    const bool ok = capture(png, err);
    settings_close();
    return ok;
}

bool settings_actions(const SettingsHost& host, const std::string& script, std::string& log)
{
    if (!settings_is_open()) settings_open(host);
    if (!wait_open()) { log += "the settings window did not open\n"; return false; }
    size_t at = 0;
    bool ok = true;
    while (at < script.size()) {
        while (at < script.size() && script[at] == ' ') at++;
        size_t end = script.find(' ', at);
        const std::string tok = script.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = end == std::string::npos ? script.size() : end;
        if (tok.empty()) continue;
        HWND wnd = g_w.wnd;
        std::string note, shown = tok;   // shown: the token as logged (UTF-8)
        const size_t colon = tok.find(':');
        const std::string verb = tok.substr(0, colon), arg = colon == std::string::npos ? "" : tok.substr(colon + 1);
        if (!wnd && verb != "wait") { log += tok + ": the window is closed\n"; ok = false; continue; }
        if (verb == "click" || verb == "state") {
            const int res_target = arg == "resauto" ? 0 : arg == "res720" ? 720 : arg == "res1080" ? 1080
                                 : arg == "res1440" ? 1440 : arg == "res2160" ? 2160 : arg == "res2880" ? 2880 : -1;
            if (res_target >= 0) {
                if (verb == "click") {
                    if (!select_res(res_target)) { log += tok + ": resolution unavailable\n"; ok = false; continue; }
                }
                note = selected_res() == res_target ? " -> checked" : " -> unchecked";
            } else {
                int id = arg == "glitch" ? IDC_GLITCH
                       : arg == "run" ? IDC_RUN : arg == "default" ? IDC_DEFAULT : arg == "save" ? IDC_SAVE
                       : arg == "apply" ? IDC_APPLY : arg == "preview" ? IDC_PREVIEW
                       : arg == "col_game" ? IDC_COL_GAME : arg == "col_hue" ? IDC_COL_HUE : arg == "col_custom" ? IDC_COL_CUSTOM
                       : key_index(arg.c_str()) >= 0 ? IDC_FX + key_index(arg.c_str()) : -1;
                HWND c = id >= 0 ? GetDlgItem(wnd, id) : nullptr;
                if (!c) { log += tok + ": no such control\n"; ok = false; continue; }
                if (verb == "click") SendMessageW(c, BM_CLICK, 0, 0);
                const LRESULT s = SendMessageW(c, BM_GETCHECK, 0, 0);
                const LONG st = GetWindowLongW(c, GWL_STYLE) & 0xF;
                if (st == BS_AUTOCHECKBOX || st == BS_AUTORADIOBUTTON) note = s == BST_CHECKED ? " -> checked" : " -> unchecked";
            }
        } else if (verb == "hold") {
            const int v = atoi(arg.c_str());
            SendMessageW(g_w.hold, TBM_SETPOS, TRUE, v);
            SendMessageW(wnd, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, v), (LPARAM)g_w.hold);
            wchar_t b[64] = {};
            GetWindowTextW(g_w.hold_val, b, 64);
            note = " -> step " + std::to_string((int)SendMessageW(g_w.hold, TBM_GETPOS, 0, 0)) + ", " + fury_utf8(b);
        } else if (verb == "morphwait") {
            const int v = atoi(arg.c_str());
            SendMessageW(g_w.wait, TBM_SETPOS, TRUE, v);
            SendMessageW(wnd, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, v), (LPARAM)g_w.wait);
            wchar_t b[64] = {};
            GetWindowTextW(g_w.wait_val, b, 64);
            note = " -> step " + std::to_string((int)SendMessageW(g_w.wait, TBM_GETPOS, 0, 0)) + ", " + fury_utf8(b);
        } else if (verb == "slider") {
            const int v = atoi(arg.c_str());
            HWND c = GetDlgItem(wnd, IDC_SLIDER);
            SendMessageW(c, TBM_SETPOS, TRUE, v);
            SendMessageW(wnd, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, v), (LPARAM)c);
            note = " -> " + std::to_string((int)SendMessageW(c, TBM_GETPOS, 0, 0));
        } else if (verb == "hue") {
            const int v = atoi(arg.c_str());
            SendMessageW(g_w.hue, TBM_SETPOS, TRUE, v);
            SendMessageW(wnd, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, v), (LPARAM)g_w.hue);
            wchar_t b[32] = {};
            GetWindowTextW(g_w.hue_val, b, 32);
            note = " -> " + std::to_string((int)SendMessageW(g_w.hue, TBM_GETPOS, 0, 0)) + ", shown " + fury_utf8(b);
        } else if (verb == "pick") {
            // What the colour dialog would return for particles or ramp: set on
            // the window's thread as the dialog's result is (set_custom).
            const size_t eq = arg.find('=');
            const std::string which = arg.substr(0, eq), val = eq == std::string::npos ? "" : arg.substr(eq + 1);
            const int i = which == "particles" ? 0 : which == "ramp" ? 1 : -1;
            unsigned rgb = 0;
            float hh = 0, ss = 0;
            COLORREF c = 0;
            if (i >= 0 && val.size() == 7 && val[0] == '#' && sscanf(val.c_str() + 1, "%x", &rgb) == 1)
                c = RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
            else if (i >= 0 && sscanf(val.c_str(), "%f/%f", &hh, &ss) == 2) {
                float lin[3];
                fury_hsv_rgb(hh, ss, 1.0, lin);
                c = swatch_rgb(lin);
            } else { log += tok + ": pick:particles|ramp=#rrggbb|<h>/<s>\n"; ok = false; continue; }
            SendMessageW(wnd, WM_TEST_PICK, (WPARAM)i, (LPARAM)c);
            char b[96];
            snprintf(b, sizeof b, " -> h %.6g s %.6g", (double)g_w.col.h[i], (double)g_w.col.s[i]);
            note = b;
        } else if (verb == "colours") {
            COLORREF hue[2], cus[2];
            swatch_colours(hue, cus);
            char b[256];
            snprintf(b, sizeof b, " -> %s; swatches hue #%02x%02x%02x #%02x%02x%02x, custom #%02x%02x%02x #%02x%02x%02x; enabled hue %d, custom %d",
                     read_colours().spec().c_str(), GetRValue(hue[0]), GetGValue(hue[0]), GetBValue(hue[0]), GetRValue(hue[1]),
                     GetGValue(hue[1]), GetBValue(hue[1]), GetRValue(cus[0]), GetGValue(cus[0]), GetBValue(cus[0]),
                     GetRValue(cus[1]), GetGValue(cus[1]), GetBValue(cus[1]), IsWindowEnabled(g_w.hue) ? 1 : 0,
                     IsWindowEnabled(g_w.pick[0]) ? 1 : 0);
            note = b;
        } else if (verb == "enabled") {
            HWND c = arg == "preview" ? g_w.preview : arg == "openfolder" ? g_w.open_folder : arg == "hue" ? g_w.hue
                   : arg == "particles" ? g_w.pick[0] : arg == "ramp" ? g_w.pick[1] : nullptr;
            if (!c) { log += tok + ": no such control\n"; ok = false; continue; }
            note = IsWindowEnabled(c) ? " -> enabled" : " -> disabled";
        } else if (verb == "lastpreview") {
            note = " -> " + fury_utf8(g_last_preview);
        } else if (verb == "tree" || verb == "treestate" || verb == "select") {
            // The node by its path, in the script's code page; its checkbox
            // clicked as a mouse click on it would (on the window's thread).
            std::wstring p(arg.size(), L'\0');
            p.resize((size_t)MultiByteToWideChar(CP_ACP, 0, arg.c_str(), (int)arg.size(), &p[0], (int)p.size()));
            p = fury_models_norm(p);
            shown = verb + ":" + fury_utf8(p);
            int found = -1;
            for (size_t i = 0; i < g_w.nodes.size() && found < 0; i++)
                if (same_path(g_w.nodes[i].rel, p) || (!g_w.nodes[i].folder && same_path(g_w.nodes[i].rel, p + L".points2")))
                    found = (int)i;
            if (found < 0) { log += tok + ": no such model or folder\n"; ok = false; continue; }
            if (verb == "select") {   // the name clicked: the tree's selection (TVN_SELCHANGED to the window)
                SendMessageW(g_w.tree, TVM_SELECTITEM, TVGN_CARET, (LPARAM)g_w.items[found]);
                note = std::string(" -> selected") + (g_w.nodes[found].folder ? " (folder)" : " (model)");
            } else if (verb == "tree") {
                // A click where the tree draws the item's checkbox: the
                // middle of the state image left of the text (found by the
                // tree's own hit test), handled as NM_CLICK's (tree_click).
                RECT r{};
                HTREEITEM item = g_w.items[found];
                memcpy(&r, &item, sizeof item);   // TVM_GETITEMRECT takes the item in the rectangle
                SendMessageW(g_w.tree, TVM_ENSUREVISIBLE, 0, (LPARAM)g_w.items[found]);
                SendMessageW(g_w.tree, TVM_GETITEMRECT, TRUE, (LPARAM)&r);   // the text's rectangle
                const int cy = (r.top + r.bottom) / 2;
                int x0 = -1, x1 = -1;
                for (int x = r.left - 1; x >= 0; x--) {
                    TVHITTESTINFO hit{};
                    hit.pt = { x, cy };
                    SendMessageW(g_w.tree, TVM_HITTEST, 0, (LPARAM)&hit);
                    const bool on = hit.hItem == g_w.items[found] && (hit.flags & TVHT_ONITEMSTATEICON);
                    if (on && x1 < 0) x1 = x;
                    if (on) x0 = x;
                    else if (x1 >= 0) break;
                }
                if (x0 < 0) { log += tok + ": no checkbox left of the item's text\n"; ok = false; continue; }
                if (!SendMessageW(wnd, WM_TREE_CLICK, 0, MAKELPARAM((x0 + x1) / 2, cy))) {
                    log += tok + ": the click did not toggle\n"; ok = false; continue;
                }
            }
            const int s = g_w.mstate[found];
            if (verb != "select") note = s == 1 ? " -> checked" : s == 2 ? " -> partly" : " -> unchecked";
        } else if (verb == "models") {
            int files = 0;
            const std::vector<std::wstring> sel = tree_selection(&files);
            note = " -> " + std::to_string(files) + " files:";
            for (const std::wstring& s : sel) note += " " + fury_utf8(s);
        } else if (verb == "status") {
            wchar_t b[512] = {};
            GetWindowTextW(g_w.status, b, 512);
            note = " -> \"" + fury_utf8(b) + "\"";
        } else if (verb == "key" && arg == "esc") {
            GUITHREADINFO gi{ sizeof gi };
            GetGUIThreadInfo(GetWindowThreadProcessId(wnd, nullptr), &gi);
            HWND f = gi.hwndFocus ? gi.hwndFocus : wnd;
            PostMessageW(f, WM_KEYDOWN, VK_ESCAPE, 0x00010001);
            PostMessageW(f, WM_KEYUP, VK_ESCAPE, 0xC0010001);
        } else if (verb == "close") {
            PostMessageW(wnd, WM_CLOSE, 0, 0);
        } else if (verb == "shot") {
            std::string err;
            const std::wstring p(arg.begin(), arg.end());
            if (!capture(p, err)) { note = ": " + err; ok = false; }
        } else if (verb == "wait") {
            Sleep((DWORD)atoi(arg.c_str()));
        } else {
            log += tok + ": unknown\n"; ok = false; continue;
        }
        Sleep(150);   // the window's thread handles what was posted
        log += shown + note + (g_w.wnd ? "" : " (window closed)") + "\n";
    }
    return ok;
}
