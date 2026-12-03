// BackgroundAnimFury's CPU side; see fury_logic.h. Addresses are the 02.51
// EBOOT's (docs/background_logic.md).
#include "fury_logic.h"

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

// ---- the game's float operations ----------------------------------------
// Double then single is exact for + - * / (53 >= 2*24 + 2 bits); a fused
// multiply-add is rounded once, to single, as the PPU does (the capture's
// bits say so; the port's lift rounds it twice).
static float F(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static float fadds(float a, float b) { return (float)((double)a + (double)b); }
static float fsubs(float a, float b) { return (float)((double)a - (double)b); }
static float fmuls(float a, float b) { return (float)((double)a * (double)b); }
static float fdivs(float a, float b) { return (float)((double)a / (double)b); }
// a * c + b rounded once. MinGW's fmaf is not; the product is exact in
// double, and the sum's rounding error (TwoSum) breaks the one case double
// then single gets wrong: a double sum that lands on a single midpoint.
static float fma1(float a, float c, float b)
{
    const double p = (double)a * (double)c, s = p + (double)b;
    const double bv = s - p, e = (p - (s - bv)) + ((double)b - bv);
    uint64_t u; memcpy(&u, &s, 8);
    if ((u & 0x1FFFFFFFu) == 0x10000000u && e != 0.0) {
        u += (e > 0) == (s > 0) ? 1 : -1;
        double t; memcpy(&t, &u, 8);
        return (float)t;
    }
    return (float)s;
}
static float fmadds(float a, float c, float b) { return fma1(a, c, b); }
static float fmsubs(float a, float c, float b) { return fma1(a, c, -b); }
static float vmadd(float a, float c, float b) { return fma1(a, c, b); }            // vmaddfp
static float vnmsub(float a, float c, float b) { return -fma1(a, c, -b); }         // vnmsubfp
static float clampf(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }  // vminfp, vmaxfp

// Music Pulse Base and Factor as the render stores them over the
// envsettings' 0.7 and 1.1 each frame (0xA65FC), when the byte at 0x7A7C24
// is 0. When it is not (the game's 30 fps mode) the render stores 0.9 and
// 0.65 instead (0xA9DF0): not taken here, the wallpaper runs at 60 only
// (set_fps(30) keeps these).
static const float kPulseBase = 0.6f, kPulseFactor = 1.2f;   // 0x3F19999A, 0x3F99999A

// ---- the particles' colours (fury_logic.h FuryColours) -------------------
void fury_rgb_hsv(const float rgb[3], double& h, double& s, double& v)
{
    const double r = rgb[0], g = rgb[1], b = rgb[2];
    const double mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    const double mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    const double d = mx - mn;
    v = mx;
    s = mx > 0.0 ? d / mx : 0.0;
    if (d <= 0.0) { h = 0.0; return; }
    if (mx == r) h = 60.0 * ((g - b) / d);
    else if (mx == g) h = 60.0 * ((b - r) / d + 2.0);
    else h = 60.0 * ((r - g) / d + 4.0);
    if (h < 0.0) h += 360.0;
    if (h >= 360.0) h -= 360.0;
}

void fury_hsv_rgb(double h, double s, double v, float out[3])
{
    h = fmod(h, 360.0);
    if (h < 0.0) h += 360.0;
    s = s < 0.0 ? 0.0 : s > 1.0 ? 1.0 : s;
    const double hh = h / 60.0;
    int i = (int)floor(hh);
    const double f = hh - i;
    i %= 6;
    const double p = v * (1.0 - s), q = v * (1.0 - s * f), t = v * (1.0 - s * (1.0 - f));
    double r, g, b;
    switch (i) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
    }
    out[0] = (float)r; out[1] = (float)g; out[2] = (float)b;
}

// The per-hue brightness table (fury_logic.h FuryColours): K at 0, 30, ..
// 330 degrees of a colour's own hue. Fitted on fury_frames' sweep (720p
// modes_fx_start, glitch and start effect on, music pinned, exposure free;
// hue shifts 0..330 in 30-degree steps; static f600, f900, morph f300, f900):
// the mean linear peak channel of the game image's lit pixels (max channel
// >= 10/255) against the game's. Start 1/(1 + excess) without a table, then
// twice K(a) /= 1 + r(a - 9 deg) (r the mean excess of the 4 shots at that
// shift; 9 deg ~ between the game colours' hues). With this table (the
// third sweep, 2026-11-28): mean per hue -2.8 .. +2.8 %, single shots -7.7
// .. +10.1 % (static f600 at +240; before any table -7 .. +23 %, shots -11
// .. +35 %). Logs: the sweep's table/iter3 folder (not kept here).
static double g_colour_k[12] = { 0.9991, 1.1445, 1.1353, 1.1003, 1.0168, 1.0188, 0.8774, 0.8160, 0.7154, 0.7432, 0.7855, 0.9494 };

void fury_colours_set_table(const double k[12]) { memcpy(g_colour_k, k, sizeof g_colour_k); }
const double* fury_colours_table() { return g_colour_k; }

// K at hue h (linear between the 12 points, wrapping), blended toward 1 by
// the saturation s: 1 + s (K(h) - 1), so a grey (s 0, no hue) gets 1.
static double colour_k(double h, double s)
{
    h = fmod(h, 360.0);
    if (h < 0.0) h += 360.0;
    const double x = h / 30.0;
    int i = (int)floor(x);
    const double f = x - i;
    i %= 12;
    const double k = g_colour_k[i] + (g_colour_k[(i + 1) % 12] - g_colour_k[i]) * f;
    s = s < 0.0 ? 0.0 : s > 1.0 ? 1.0 : s;
    return 1.0 + s * (k - 1.0);
}

void fury_colours_resolve(const FuryColours& c, const float P[3], const float R[3], float out_p[3], float out_r[3])
{
    const float* game[2] = { P, R };
    float* out[2] = { out_p, out_r };
    for (int i = 0; i < 2; i++) {
        double h, s, v;
        fury_rgb_hsv(game[i], h, s, v);
        if (c.mode == FuryColours::kGame) { memcpy(out[i], game[i], 3 * sizeof(float)); continue; }
        double nh = h, ns = s;
        if (c.mode == FuryColours::kHue) nh = h + (double)c.hue;
        else {
            if (c.h[i] >= 0.0f) nh = c.h[i];
            if (c.s[i] >= 0.0f) ns = c.s[i];
        }
        // The value: the game colour's peak, times K of the new colour over K
        // of the game colour's own (exactly 1 when hue and saturation are
        // the game's own: hue shift 0, an untouched custom colour).
        const double kn = colour_k(nh, ns), kg = colour_k(h, s);
        fury_hsv_rgb(nh, ns, kn == kg ? v : v * (kn / kg), out[i]);
    }
}

bool FuryColours::parse(const std::string& spec)
{
    FuryColours c;
    if (spec == "game") { *this = c; return true; }
    auto num = [](const std::string& t, float& x) {
        char* end = nullptr;
        x = strtof(t.c_str(), &end);
        return !t.empty() && end && !*end && std::isfinite(x);
    };
    if (spec.compare(0, 4, "hue:") == 0) {
        c.mode = kHue;
        if (!num(spec.substr(4), c.hue)) return false;
        *this = c;
        return true;
    }
    if (spec.compare(0, 7, "custom:") != 0) return false;
    c.mode = kCustom;
    std::vector<std::string> t;
    for (size_t at = 7;;) {
        const size_t sl = spec.find('/', at);
        t.push_back(spec.substr(at, sl == std::string::npos ? std::string::npos : sl - at));
        if (sl == std::string::npos) break;
        at = sl + 1;
    }
    if (t.size() == 2 && t[0].size() == 7 && t[0][0] == '#' && t[1].size() == 7 && t[1][0] == '#') {
        for (int i = 0; i < 2; i++) {
            char* end = nullptr;
            const unsigned long x = strtoul(t[i].c_str() + 1, &end, 16);
            if (!end || *end) return false;
            // sRGB bytes as a screen shows them, to linear (the programs' colours are)
            float rgb[3];
            for (int k = 0; k < 3; k++) {
                const double e = (double)((x >> (16 - 8 * k)) & 255) / 255.0;
                rgb[k] = (float)(e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4));
            }
            double h, s, v;
            fury_rgb_hsv(rgb, h, s, v);
            c.h[i] = (float)h; c.s[i] = (float)s;
        }
    } else if (t.size() == 4) {
        for (int i = 0; i < 2; i++)
            if (!num(t[2 * i], c.h[i]) || !num(t[2 * i + 1], c.s[i])) return false;
    } else return false;
    *this = c;
    return true;
}

const char* const FuryColours::kIniKeys[] = { "mode", "hue", "particles", "ramp", nullptr };

bool FuryColours::set_ini(const std::string& key, const std::string& value)
{
    if (key == "mode") {
        if (value == "game") mode = kGame;
        else if (value == "hue") mode = kHue;
        else if (value == "custom") mode = kCustom;
        else return false;
        return true;
    }
    if (key == "hue") {
        char* end = nullptr;
        const float x = strtof(value.c_str(), &end);
        if (value.empty() || !end || (*end && *end != ' ') || !std::isfinite(x)) return false;
        hue = x;
        return true;
    }
    if (key == "particles" || key == "ramp") {
        const int i = key == "ramp";
        float a = 0, b = 0;
        if (sscanf(value.c_str(), "%f %f", &a, &b) != 2 || !std::isfinite(a) || !std::isfinite(b)) return false;
        h[i] = a < 0.0f ? -1.0f : a;
        s[i] = b < 0.0f ? -1.0f : b > 1.0f ? 1.0f : b;
        return true;
    }
    return false;
}

std::string FuryColours::ini_value(const std::string& key) const
{
    char b[64] = {};
    if (key == "mode") return mode == kHue ? "hue" : mode == kCustom ? "custom" : "game";
    if (key == "hue") snprintf(b, sizeof b, "%g", (double)hue);
    else if (key == "particles" || key == "ramp") {
        const int i = key == "ramp";
        snprintf(b, sizeof b, "%g %g", (double)h[i], (double)s[i]);
    }
    return b;
}

std::string FuryColours::spec() const
{
    char b[128];
    if (mode == kHue) snprintf(b, sizeof b, "hue:%g", (double)hue);
    else if (mode == kCustom) snprintf(b, sizeof b, "custom:%g/%g/%g/%g", (double)h[0], (double)s[0], (double)h[1], (double)s[1]);
    else snprintf(b, sizeof b, "game");
    return b;
}

// ---- fury.envsettings -----------------------------------------------------
static const char kEnvMagic[8] = { 'F', 'U', 'R', 'Y', 'E', 'N', 'V', 0 };
static const uint32_t kEnvVersion = 1;
static_assert(sizeof(FuryPath) == 22 * 4 && sizeof(FuryDynPath) == 4 + 4 * sizeof(FuryPath), "FuryEnv has padding");

bool FuryEnv::save(const std::string& path, std::string& err) const
{
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { err = "cannot write " + path; return false; }
    const uint32_t head[2] = { kEnvVersion, (uint32_t)sizeof(FuryEnv) };
    const bool ok = fwrite(kEnvMagic, 8, 1, f) == 1 && fwrite(head, sizeof head, 1, f) == 1 && fwrite(this, sizeof(FuryEnv), 1, f) == 1;
    if (fclose(f) != 0 || !ok) { err = "cannot write " + path; return false; }
    return true;
}

bool FuryEnv::load(const std::string& path, std::string& err)
{
    {   // the derived file (save())
        FILE* b = fopen(path.c_str(), "rb");
        if (!b) { err = "cannot open " + path; return false; }
        char magic[8] = {};
        uint32_t head[2] = {};
        const bool derived = fread(magic, 8, 1, b) == 1 && !memcmp(magic, kEnvMagic, 8);
        if (derived) {
            FuryEnv e;
            const bool ok = fread(head, sizeof head, 1, b) == 1 && head[0] == kEnvVersion && head[1] == sizeof(FuryEnv) &&
                            fread(&e, sizeof e, 1, b) == 1;
            fclose(b);
            if (!ok) { err = path + ": not a version-1 settings file of this build"; return false; }
            *this = e;
            return true;
        }
        fclose(b);
    }
    std::ifstream f(path);
    if (!f) { err = "cannot open " + path; return false; }
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
        const size_t q = line.find('"', 1), eq = line.find('=', q);
        if (line.empty() || line[0] != '"' || q == std::string::npos || eq == std::string::npos) continue;
        const std::string key = line.substr(1, q - 1);
        std::istringstream vs(line.substr(eq + 1));
        float v[3]{};
        for (float& x : v) vs >> x;
        n++;
        if (key == "Particle Colour") memcpy(particle_colour, v, sizeof v);
        else if (key == "Particle Ramp Colour") memcpy(ramp_colour, v, sizeof v);
        int i = -1, j = -1;
        char group[16] = {}, field[48] = {}, sub[32] = {};
        if (sscanf(key.c_str(), "%15[a-zA-Z][%d].%47s", group, &i, field) != 3 || i < 0 || i > 7) continue;
        FuryPath* p = !strcmp(group, "staticPaths") ? &stat[i] : !strcmp(group, "morphPaths") ? &morph[i] : nullptr;
        if (!strcmp(group, "dynamicPaths") && i < 4) {
            // dynamicPaths[i].effectMode, dynamicPaths[i].sections[j].<field>
            if (!strcmp(field, "effectMode")) { dyn[i].effect_mode = (int)v[0]; continue; }
            if (sscanf(field, "sections[%d].%31s", &j, sub) != 2 || j < 0 || j > 3) continue;
            p = &dyn[i].sec[j];
            memcpy(field, sub, sizeof sub);
        }
        if (!p) continue;
        const std::string k = field;
        if (k == "pointSize") p->point_size = v[0];
        else if (k == "fovy") p->fovy = v[0];
        else if (k == "duration") p->duration = v[0];
        else if (k == "dofStart") p->dof_start = v[0];
        else if (k == "dofStrength") p->dof_strength = v[0];
        else if (k == "dofFactor") p->dof_factor = v[0];
        else if (k == "fogStart") p->fog_start = v[0];
        else if (k == "fogLength") p->fog_length = v[0];
        else if (k == "fogExponent") p->fog_exponent = v[0];
        else if (k == "effectMode") p->effect_mode = (int)v[0];
        else if (k == "start") memcpy(p->start, v, sizeof v);
        else if (k == "end") memcpy(p->end, v, sizeof v);
        else if (k == "focusStart") memcpy(p->focus_start, v, sizeof v);
        else if (k == "focusEnd") memcpy(p->focus_end, v, sizeof v);
    }
    if (!n) { err = path + ": no settings"; return false; }
    return true;
}

// ---- the clouds ------------------------------------------------------------
const char* const kFuryCloudNames[19] = {
    "ag_systems_c1", "ag_systems_n1", "assegai_c1", "assegai_n1", "auricom_c1", "detonator", "egx_c1",
    "feisar_c1", "goteki_c1", "harimau_c1", "harimau_n1", "icaras_c1", "mirage_c1", "mirage_n1",
    "piranha_c1", "qirex_c1", "qirex_n1", "triakis_c1", "triakis_n1" };

bool fury_load_cloud_boxes(const std::string& dir, FuryCloudBox out[19], std::string& err)
{
    for (int i = 0; i < 19; i++) {
        const std::string path = dir + "/" + kFuryCloudNames[i] + ".points2";
        std::ifstream f(path, std::ios::binary);
        unsigned char h[0x28];
        if (!f.read((char*)h, sizeof h)) { err = "cannot read " + path; return false; }
        // big-endian f32 x3 at +0x10 (min) and +0x1C (max)
        for (int k = 0; k < 6; k++) {
            const unsigned char* b = h + 0x10 + 4 * k;
            const float v = F((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]);
            (k < 3 ? out[i].min : out[i].max)[k % 3] = v;
        }
        out[i].valid = true;
    }
    return true;
}

#ifndef _WIN32
FILE* fury_wfopen(const std::wstring& path, const char* mode)
{
    std::string s;   // wchar_t is UTF-32 here
    for (wchar_t wc : path) {
        const uint32_t c = (uint32_t)wc;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | c >> 6); s += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { s += (char)(0xE0 | c >> 12); s += (char)(0x80 | (c >> 6 & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
        else { s += (char)(0xF0 | c >> 18); s += (char)(0x80 | (c >> 12 & 0x3F)); s += (char)(0x80 | (c >> 6 & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
    }
    return fopen(s.c_str(), mode);
}
#endif

bool fury_read_cloud_header(const std::wstring& path, FuryCloudBox& box, uint32_t& count, uint32_t& data, std::string& err)
{
    box = FuryCloudBox();
#ifdef _WIN32
    FILE* f = _wfopen(path.c_str(), L"rb");
#else
    FILE* f = fury_wfopen(path, "rb");
#endif
    if (!f) { err = "cannot open"; return false; }
    unsigned char h[0x80];
    const size_t got = fread(h, 1, sizeof h, f);
    fseek(f, 0, SEEK_END);
#ifdef _WIN32
    const long long size = _ftelli64(f);
#else
    const long long size = (long long)ftello(f);
#endif
    fclose(f);
    if (got < sizeof h) { err = "shorter than the 128-byte header"; return false; }
    auto be32 = [&](size_t o) { return (uint32_t)h[o] << 24 | (uint32_t)h[o + 1] << 16 | (uint32_t)h[o + 2] << 8 | h[o + 3]; };
    count = be32(4);
    const uint32_t stride = be32(8);
    data = be32(0x28);
    if (stride != 16) { err = "stride " + std::to_string(stride) + ", not 16"; return false; }
    if (count == 0) { err = "no points"; return false; }
    if (data < 0x80 || (long long)data + (long long)count * 16 > size) {
        err = std::to_string(count) + " records at " + std::to_string(data) + " run past the end (" + std::to_string(size) + " bytes)";
        return false;
    }
    for (int k = 0; k < 6; k++) (k < 3 ? box.min : box.max)[k % 3] = F(be32(0x10 + 4 * k));
    for (int a = 0; a < 3; a++)
        if (!std::isfinite(box.min[a]) || !std::isfinite(box.max[a]) || box.min[a] > box.max[a] || (a == 2 && !(box.min[a] < box.max[a]))) {
            err = "bounding box not finite, or empty along z";
            return false;
        }
    box.valid = true;
    return true;
}

// ---- rand() (0x3FD6B0) -----------------------------------------------------
int32_t FuryRand::next()
{
    auto lcg = [](uint32_t x) { return x * 1664525u + 1013904223u; };
    if (!init_) {   // srand's state, warmed up 8 steps, then the shuffle table
        for (int i = 0; i < 8; i++) s_ = lcg(s_);
        for (uint32_t& t : t_) t = s_ = lcg(s_);
        y_ = t_[31];
        init_ = true;
    }
    s_ = lcg(s_);
    const uint32_t i = y_ & 31;
    y_ = t_[i];
    t_[i] = s_;
    return (int32_t)(y_ & 0x3FFFFFFF);
}

// int((float)r * k): fcfid, frsp, fmuls, fctiwz
static int scale_rand(int32_t r, float k) { return (int)fmuls((float)(double)r, k); }

// ---- the sub-effect scripts (0x7014E8; 3 more for OnEnable at 0x701504) ---
static const uint32_t kNoScript[] = { 0 };   // 0x5FF108: no script running
static const uint32_t kScript0[] = { 0x03, 0x04, 0x07, 0x25, 0x02, 0x24, 0x23, 0x25, 0x26, 0x26, 0x27, 0x28, 0x28, 0x2F,
                                     0x27, 0x28, 0x27, 0x30, 0x2F, 0x27, 0x28, 0x26, 0 };
static const uint32_t kScript1[] = { 0x04, 0x06, 0x08, 0x06, 0x26, 0x24, 0x23, 0x24, 0x27, 0x28, 0x1F, 0x23, 0x23, 0x27,
                                     0x26, 0 };
static const uint32_t kScript2[] = { 0x03, 0x06, 0x26, 0x26, 0x27, 0x23, 0x27, 0x30, 0x23, 0x30, 0x27, 0x12, 0x23, 0x2F,
                                     0x28, 0x27, 0x26, 0x26, 0 };
static const uint32_t kScript3[] = { 0x03, 0x06, 0x07, 0x08, 0x23, 0x26, 0x26, 0x2F, 0x30, 0x27, 0x26, 0x23, 0 };
static const uint32_t kScript4[] = { 0x04, 0x06, 0x08, 0x23, 0x27, 0x23, 0x0A, 0x30, 0x1D, 0x30, 0x27, 0x26, 0 };
static const uint32_t kScript5[] = { 0x04, 0x06, 0x08, 0x23, 0x22, 0x23, 0x23, 0x26, 0x26, 0x0A, 0x27, 0x1E, 0x27, 0x30,
                                     0x30, 0x28, 0x27, 0x12, 0x2E, 0x2F, 0x28, 0x29, 0x28, 0x26, 0 };
static const uint32_t kScript6[] = { 0x03, 0x04, 0x04, 0x05, 0x09, 0x09, 0x08, 0x07, 0x06, 0x26, 0x27, 0x28, 0x2F, 0x30,
                                     0x27, 0x23, 0x22, 0x23, 0x23, 0x24, 0x28, 0x25, 0x28, 0x31, 0x30, 0x28, 0x27, 0x27,
                                     0x12, 0x2F, 0x30, 0x28, 0x29, 0x28, 0x27, 0x2F, 0x26, 0x24, 0 };
static const uint32_t* const kScripts[7] = { kScript0, kScript1, kScript2, kScript3, kScript4, kScript5, kScript6 };
// OnEnable's three (0x701504 -> 0x73CFD0, 0x73CFF4, 0x73D020)
static const uint32_t kStart0[] = { 0x26, 0x27, 0x0D, 0x2F, 0x24, 0x23, 0x27, 0x26, 0 };
static const uint32_t kStart1[] = { 0x26, 0x27, 0x26, 0x24, 0x23, 0x2F, 0x22, 0x2F, 0x27, 0x26, 0 };
static const uint32_t kStart2[] = { 0x07, 0x26, 0x27, 0x27, 0x2E, 0x24, 0x23, 0x22, 0x2F, 0x24, 0x27, 0x26, 0x07, 0 };
static const uint32_t* const kStartScripts[3] = { kStart0, kStart1, kStart2 };

// The strip groups of 0x46B64: ops 0x26-0x2D, 0x2E-0x35, 0x36-0x3D, 0x3E-0x45,
// strip height 0.002 .. 0.008, u shift (op - first + 1) * 0.005.
static bool strip_op(int op, float& h, float& shift)
{
    if (op < 0x26 || op > 0x45) return false;
    const int g = (op - 0x26) / 8;
    static const uint32_t hs[4] = { 0x3b03126f, 0x3b83126f, 0x3bc49ba6, 0x3c03126f };
    h = F(hs[g]);
    shift = fmuls((float)(op - (0x25 + 8 * g)), F(0x3ba3d70a));
    return true;
}

int fury_fx_strips(int op, int W, int H, FuryStrip* out, int max)
{
    float h, shift;
    if (!strip_op(op, h, shift)) return 0;
    const float fh = (float)H;
    const int hp = (int)fmuls(h, fh);
    int n = 0;
    bool plus = true;
    for (float y = 0.0f; y < 1.0f; y = fadds(y, h), plus = !plus, n++) {
        if (!out || n >= max) continue;
        // func_00056668(x 0, y, W, h; u0 = +-shift, v0 = y, du 1, dv h)
        FuryStrip& s = out[n];
        s.x = 0; s.y = (int)fmuls(fh, y); s.w = W; s.h = hp;
        s.shift = plus ? shift : -shift;
        const float u0 = s.shift, u1 = fadds(u0, 1.0f), v0 = y, v1 = fadds(y, h);
        const float q[4][4] = { { -1, -1, u0, v1 }, { 1, -1, u1, v1 }, { 1, 1, u1, v0 }, { -1, 1, u0, v0 } };
        memcpy(s.v, q, sizeof q);
    }
    return n;
}

// ---- the blend and quad opcodes (jump table 0x46630, op - 3) ---------------
// 0x449BC's integer noise: x ^= x << 13, then x (x^2 15731 + 789221) +
// 1376312589, low 31 bits (mulli/mullw/addis/addi, clrldi 33); then
// 1 - H 2^-30 in double (fmadd, exact) rounded to single (frsp): (-1, 1].
static float fx_noise(uint32_t x)
{
    x ^= x << 13;
    const uint32_t hsh = (x * (x * x * 15731u + 789221u) + 1376312589u) & 0x7FFFFFFFu;
    return (float)(1.0 - (double)hsh * (1.0 / 1073741824.0));
}

// 2n - 0.5 clamped to [0, 1] (fadds, fsubs, fsel, fsel).
static float fx_unit(float n)
{
    float t = fsubs(fadds(n, n), 0.5f);
    if (fsubs(t, 1.0f) >= 0.0f) t = 1.0f;
    if (!(t >= 0.0f)) t = 0.0f;
    return t;
}

FuryFxDraw fury_fx_draw(int op, int32_t seed, int W, int H)
{
    FuryFxDraw d;
    d.seed_after = seed;
    // The runner's viewport (0x46594): x, y 0 (the -1 arguments), w, h the
    // target's; set before every step.
    d.x = 0; d.y = 0; d.w = W; d.h = H;
    if (op >= 0x03 && op <= 0x0B) {
        // 0.1 .. 0.9, as the jump targets load them (0x46820 .. 0x46FFC)
        static const uint32_t a[9] = { 0x3dcccccd, 0x3e4ccccd, 0x3e99999a, 0x3ecccccd, 0x3f000000,
                                       0x3f19999a, 0x3f333333, 0x3f4ccccd, 0x3f666666 };
        d.kind = FuryFxDraw::kBlend;
        d.alpha = F(a[op - 3]);
        return d;
    }
    if (op == 0x0C) { d.kind = FuryFxDraw::kClear; return d; }
    if (op >= 0x26 && op <= 0x45) { d.kind = FuryFxDraw::kStrips; return d; }
    if (op < 0x0D || op > 0x25) return d;
    d.kind = FuryFxDraw::kLevel;
    // 0x447B0's arguments: the level, the rectangle's size and offset as
    // fractions of the viewport. 21-25 (0x46F2C, 0x46768, 0x46C64 ..): level
    // 5 .. 1, size 1, offset 0.
    int level;
    float sx = 1.0f, sy = 1.0f, ox = 0.0f, oy = 0.0f;
    if (op >= 0x21) level = 0x26 - op;
    else {
        // func_000449BC(f1, f2): the size, per opcode (0x470A8 .. 0x46EEC).
        static const uint32_t f[20][2] = {
            { 0x3f666666, 0x3f733333 }, { 0x3f666666, 0x3f666666 }, { 0x3f4ccccd, 0x3f4ccccd },   // 0D 0E 0F
            { 0x3f333333, 0x3f333333 }, { 0x3f19999a, 0x3f19999a }, { 0x3f000000, 0x3f000000 },   // 10 11 12
            { 0x3ecccccd, 0x3ecccccd }, { 0x3e99999a, 0x3e99999a }, { 0x3e4ccccd, 0x3e4ccccd },   // 13 14 15
            { 0x3dcccccd, 0x3dcccccd }, { 0x3f800000, 0x3f733333 }, { 0x3f800000, 0x3f666666 },   // 16 17 18
            { 0x3f800000, 0x3f4ccccd }, { 0x3f800000, 0x3f333333 }, { 0x3f800000, 0x3f19999a },   // 19 1A 1B
            { 0x3f800000, 0x3f000000 }, { 0x3f800000, 0x3ecccccd }, { 0x3f800000, 0x3e99999a },   // 1C 1D 1E
            { 0x3f800000, 0x3e4ccccd }, { 0x3f800000, 0x3dcccccd } };                               // 1F 20
        sx = F(f[op - 0x0D][0]); sy = F(f[op - 0x0D][1]);
        const uint32_t s = (uint32_t)seed;
        // The level: noise(s + 83) times the chain's level count (its object
        // +0x24 & 15: 5, the runner's chain loop count), at least 3.
        level = (int)fmuls(fx_noise(s + 0x53), 5.0f);
        if (level <= 2) level = 3;
        // The offset: noise(s + 249) for y (s + 249 is stored back to 0xA0),
        // noise(s + 166) for x, each 2n - 0.5 in [0, 1], times what the size
        // leaves free.
        d.seed_after = (int32_t)(s + 0xF9);
        oy = fmuls(fsubs(1.0f, sy), fx_unit(fx_noise(s + 0xF9)));
        ox = fmuls(fsubs(1.0f, sx), fx_unit(fx_noise(s + 0xA6)));
    }
    // 0x447B0: x + int(w ox), y + int(h oy), int(w sx), int(h sy) (vmaddfp
    // with +0, fctiwz), into 0x56B08's cellGcmSetViewport.
    const float w = (float)W, h = (float)H;
    const int x = d.x + (int)vmadd(w, ox, 0.0f), y = d.y + (int)vmadd(h, oy, 0.0f);
    d.w = (int)vmadd(w, sx, 0.0f); d.h = (int)vmadd(h, sy, 0.0f);
    d.x = x; d.y = y;
    d.level = level;
    return d;
}

// The draws of one opcode (jump table 0x46630, op - 3).
int fury_fx_op_draws(int op)
{
    if (op >= 0x26 && op <= 0x45) return fury_fx_strips(op, 0, 0, nullptr, 0);
    if (op == 0x0C) return 0;                  // a colour clear when 0x7A7C24 is 0, no draw (0x47074)
    if (op >= 0x03 && op <= 0x25) return 1;    // 03-0B dark quad, 0D-20 func_000449BC, 21-25 func_000447B0
    return 0;                                  // 0, 1, > 0x45: none
}

// One step of func_00046000 on a script slot: the render's (0xA8F84 /
// 0xAA018, slot g+0x16E0, seed slot 0) after the update, or the frontend's
// (0x6B504, slot 0x7A2D80+0x348, seed slot 1) after that. Both gates, 0x772190
// set and func_00064F64() == 0, are taken as given. 0x46128: no step while
// the current word is 0; 0x4659C..0x465C4: timer += 0.7, at >= 1 minus 1 and
// the next word; 0x465D0: word 2 takes the slot's last opcode, no rand();
// else the opcode is stored and, on a step, rand() (0x473E8) is the slot's
// seed (also on the closing 0).
void FuryBackdrop::run_fx(FxSlot& s)
{
    s.op = 0;
    s.draws = 0;
    if (*s.word == 0) return;
    s.draws = 5;   // the target copied to 640x360 .. 40x22 (0x46358, 0x4642C)
    float t = fadds(s.timer, F(0x3f333333));   // 0.7
    bool step = false;
    if (!(t < 1.0f)) { t = fsubs(t, 1.0f); s.word++; step = true; }
    s.timer = t;
    int op = (int)*s.word;
    if (op == 2) op = s.last_op;
    else {
        s.last_op = op;
        if (step) s.stored_seed = rand_.next();
    }
    s.seed = s.stored_seed;
    s.op = op;
    s.draws += fury_fx_op_draws(op);
}

// ---- the sequence ---------------------------------------------------------
void FuryBackdrop::set_toggles(const FuryLogicToggles& t)
{
    tog_ = t;
    resolve_colours();
}

void FuryBackdrop::resolve_colours()
{
    if (env_) fury_colours_resolve(tog_.colours, env_->particle_colour, env_->ramp_colour, col_[0], col_[1]);
}

void FuryBackdrop::start(const FuryEnv& env, uint32_t seed, int height)
{
    env_ = &env;
    resolve_colours();
    height_ = height;
    // The widget's bands before its first update: the pin's base when
    // pinned (what --at frames, which run no update, read), else 0.
    for (int i = 0; i < 16; i++) { bands_[i] = pinned_ ? kPulseBase : 0.0f; peaks_[i] = sound_[i] = 0.0f; }
    glow_m_ = 0.0f;   // g+0x1770, .bss
    glow_ = fury_glow_color(0.0f, 0.0f);

    // OnEnable (0xA1C04; gated on the byte at 0xA739E0, func_00084064, taken
    // as set): the brightness pulse, then the start effect: one of the 3
    // scripts at 0x701504 (r % 3, mulhw by 0x55555556) into the frontend's
    // slot (0x7A2D80+0x348, func_00064EB4), timer 0; a script whose first word
    // is 0 would store 0x5FF108 (none of the three). Its steps run after the
    // backdrop's every frame (run_fx(fe_), step()); the slot's last opcode and
    // seed are .bss (0) here.
    rand_.seed(seed);
    const float dur = fmadds((float)(double)rand_.next(), F(0x30333333), F(0x3e4ccccd));   // 0.2 .. 0.9 s
    pulse_frame_ = 0;
    pulse_frames_ = (int)fmuls(dur, 60.0f);
    for (float& v : pulse_) v = fmsubs((float)(double)rand_.next(), F(0x31000000), 1.0f);   // -1 .. 1
    start_script_ = rand_.next() % 3;
    fe_ = FxSlot{};
    fe_.word = start_fx_on_ ? kStartScripts[start_script_] : kNoScript;
    if (!start_fx_on_) start_script_ = -1;

    // Init (0xA5238): 12 of the 19 clouds, the previous and current of them,
    // then the first path.
    rand_.seed(seed);
    hold_clock_ = 0; // the hold's clock (set_hold) starts with the first model
    since_ = 0;
    morph_end_ = 0;  // set_morph_wait counts from the first frame
    wait_relaxed_ = wait_gave_up_ = 0;
    if (models_ > 0) {
        // set_models: the table is the model set, every model equally likely.
        retable(models_, -1, -1);
    } else {
        bool used[19] = {};
        for (int n = 0; n < 12; n++) {
            int k = scale_rand(rand_.next(), F(0x32980000));   // 19 / 2^30
            if (k > 18) k = 18;
            while (used[k]) k = (k + 1) % 19;
            used[k] = true;
            table_[n] = k;
        }
        int a = scale_rand(rand_.next(), F(0x32400000)), b;    // 12 / 2^30
        if (a > 10) a = 11;
        do { b = scale_rand(rand_.next(), F(0x32400000)); if (b > 10) b = 11; } while (b == a);
        cloud_ = table_[a]; next_cloud_ = table_[b];   // +0x244, +0x248 (0xA6190)
        if (hold_ > 0.0f) next_cloud_ = cloud_;        // set_hold: the first model held (its draws made all the same)
    }
    mode_ = 0;   // the fresh clip's type (0xA5F5C): no cloud change before the first path
    nhist_ = 0;
    hist_[0] = pick_path(); nhist_ = 1;
    clock_ = 0; next_effect_ = 0;
    fx_ = FxSlot{};
    fx_.word = kNoScript;
}

// A path object's duration (vtable +0xC): static 0x5498E0, morph 0x549968,
// dynamic 0xAAF30 (the four sections' sum, in that order).
float FuryBackdrop::path_duration(int kind, int idx) const
{
    if (kind == kMorph) return env_->morph[idx].duration;
    if (kind == kDynamic) {
        const FuryPath* s = env_->dyn[idx].sec;
        return fadds(fadds(fadds(s[0].duration, s[1].duration), s[2].duration), s[3].duration);
    }
    return env_->stat[idx].duration;
}

// Its effect mode (vtable +0x24: static the literal 2, the others their
// field), as the clip keeps it: 0, 2, 5, 9, 10, 11, anything else 2.
int FuryBackdrop::path_mode(int kind, int idx) const
{
    const int m = kind == kMorph ? env_->morph[idx].effect_mode : kind == kDynamic ? env_->dyn[idx].effect_mode : 2;
    return m == 0 || m == 2 || m == 5 || m == 9 || m == 10 || m == 11 ? m : 2;
}

// PickPath (0xA2F24). If the clip's mode needs a new cloud
// (PointCloud_ModeNeedsNewCloud 0x134FC0: 5, 9, 10, 11) the next cloud
// becomes the current one and a new next is drawn from the table, unlike it.
// Then up to 64 tries: the kind (forced, or int(r 3 / 2^30): 0 static, 1
// morph, more dynamic), the index (int(r 2^-30 8), dynamic 4), rejected if
// the duration is <= 1e-4 or the path is one of the recent ones. Returns the
// path as kind * 8 + index.
// The paths the kinds allowed now can give (forced, else the toggles' kinds)
// that are no morph shot and long enough: set_morph_wait's restriction can be
// met when there is one; pass 1 avoids the path just shown when there are two.
int FuryBackdrop::calm_paths() const
{
    int allowed;
    if (forced_kind_ > 0) allowed = 1 << (forced_kind_ == kMorph || forced_kind_ == kDynamic ? forced_kind_ : kStatic);
    else allowed = (tog_.kinds & 7) ? tog_.kinds & 7 : 7;
    int n = 0;
    for (int kind = kStatic; kind <= kDynamic; kind++) {
        if (!(allowed >> kind & 1)) continue;
        for (int idx = 0; idx <= (kind == kDynamic ? 3 : 7); idx++)
            n += path_duration(kind, idx) > F(0x38d1b717) && !needs_new_cloud(path_mode(kind, idx));
    }
    return n;
}

// set_hold under set_morph_wait: the current model's time as current at the
// next cloud change, at the soonest, for a clip that ends `to_end` s from
// now: as without the wait, (clock - since) + to_end; with the wait in force
// (W > 0, a calm path allowed, the clip no morph shot) no morph shot starts
// before morph_end_ + W and the change is at a morph shot's end, so the
// later of the two (a lower bound: set_hold's "at least T" stays).
double FuryBackdrop::time_at_change(double to_end) const
{
    const double t = (hold_clock_ - since_) + to_end;
    if (morph_wait_ <= 0.0f || needs_new_cloud(mode_) || !calm_paths()) return t;
    const double w = (morph_end_ + (double)morph_wait_) - since_;
    return w > t ? w : t;
}

int FuryBackdrop::pick_path()
{
    // set_hold (T > 0): the next is decided after the path is picked (the
    // game draws it before; T = 0 keeps the game's order and draws).
    bool decide_next = false;
    if (needs_new_cloud(mode_)) {
        morph_end_ = hold_clock_;   // set_morph_wait: a morph shot ends here
        if (next_cloud_ != cloud_) since_ = hold_clock_;   // a new model from now on
        cloud_ = next_cloud_;
        if (hold_ > 0.0f) decide_next = true;
        else draw_next();
    }
    // set_morph_wait (W > 0), while under W since the last morph shot ended:
    // pass 0 is the game's loop with a morph shot rejected as a recent path
    // is; pass 1 (pass 0 found none: the recent paths cover every calm one)
    // the same without the recent paths' rule, but for the path just shown
    // (when another calm one is allowed); pass 2 the game's loop alone.
    // W = 0, or no calm path allowed: pass 2 only, the game's draws.
    const int calm = morph_wait_ > 0.0f && hold_clock_ - morph_end_ < (double)morph_wait_ ? calm_paths() : 0;
    const bool waiting = calm > 0;
    const int just_shown = calm > 1 && nhist_ > 0 ? hist_[nhist_ - 1] : -1;
    int kind = kStatic, idx = 0;
    for (int pass = waiting ? 0 : 2; pass < 3; pass++) {
        bool found = false;
        for (int tries = 0; tries < 64; tries++) {
            kind = forced_kind_;
            if (kind <= 0) {
                // The toggles' kinds (FuryLogicToggles): a kind not allowed is
                // rolled again; all allowed, one roll, the game's order.
                const int allowed = (tog_.kinds & 7) ? tog_.kinds & 7 : 7;
                for (int rolls = 0; rolls < 64; rolls++) {
                    const int k = scale_rand(rand_.next(), F(0x31400000));   // 3 / 2^30
                    kind = k <= 1 ? k : kDynamic;
                    if (allowed >> kind & 1) break;
                }
            }
            else if (kind != kMorph && kind != kDynamic) kind = kStatic;
            const int last = kind == kDynamic ? 3 : 7;
            idx = (int)fmuls(fmuls((float)(double)rand_.next(), F(0x30800000)), kind == kDynamic ? 4.0f : 8.0f);
            if (idx > last) idx = last;
            if (path_duration(kind, idx) <= F(0x38d1b717)) continue;   // 1e-4
            if (pass < 2 && needs_new_cloud(path_mode(kind, idx))) continue;   // a morph shot while waiting
            bool recent = false;
            if (pass != 1)
                for (int i = 0; i < nhist_; i++) recent |= hist_[i] == kind * 8 + idx;
            else recent = kind * 8 + idx == just_shown;
            if (!recent) { found = true; break; }
        }
        if (found) break;
        if (pass == 0) wait_relaxed_++;
        else if (pass == 1) wait_gave_up_++;
    }
    if (path_duration(kind, idx) <= F(0x38d1b717)) { kind = kStatic; idx = 0; }   // static path 0 (0xA3508)
    kind_ = kind;
    path_ = idx;
    mode_ = path_mode(kind, idx);
    duration_ = path_duration(kind, idx);
    fps_ = mode_fps_;
    frames_ = (int)fmuls(fps_, duration_);
    frame_ = 0;
    if (decide_next) {
        // set_hold: a next drawn now becomes current at the next cloud change,
        // which comes no sooner than this path's end, frames_ - 1 steps on.
        // While the current model's time as current would by then still be
        // under T, the next is the model itself (no draw: the transition
        // plays from it to itself); else it is drawn as the game draws it.
        // So a model stays current for at least T (to a frame's dt), and for
        // about T plus one cloud change at most. Under set_morph_wait the
        // change comes no sooner than morph_end_ + W either (time_at_change).
        const double at_change = time_at_change((double)(frames_ > 0 ? frames_ - 1 : 0) / (double)fps_);
        if (at_change < hold_) next_cloud_ = cloud_;
        else draw_next();
    }
    return kind * 8 + idx;
}

// PickPath's new next (0xA2F24): unlike the current, from the table; one
// model: the model itself, no draw.
void FuryBackdrop::draw_next()
{
    if (models_ == 1) next_cloud_ = cloud_;
    else if (models_ > 1) {
        do next_cloud_ = pick_model(); while (next_cloud_ == cloud_);
    } else {
        do {
            int k = scale_rand(rand_.next(), F(0x32400000));   // 12 / 2^30
            if (k > 10) k = 11;
            next_cloud_ = table_[k];
        } while (next_cloud_ == cloud_);
    }
}

void FuryBackdrop::change_path()
{
    const int id = pick_path();
    if (nhist_ <= 7) hist_[nhist_++] = id;
    else { memmove(hist_, hist_ + 1, 7 * sizeof(int)); hist_[7] = id; }
}

int FuryBackdrop::pick_model()
{
    // r < 2^30: r n / 2^30 < n, exact in 64 bits, every model's share of r
    // within one value of 2^30 / n.
    return (int)(((int64_t)rand_.next() * models_) >> 30);
}

void FuryBackdrop::retable(int n, int current, int next)
{
    models_ = n > 0 ? n : 0;
    if (!models_) return;
    const bool kept = current >= 0 && current < n;
    cloud_ = kept ? current : pick_model();
    if (!kept) since_ = hold_clock_;   // a new current model (set_hold counts from here)
    if (next >= 0 && next < n && (next != cloud_ || n == 1)) next_cloud_ = next;
    // set_hold: as at a cloud change, the next becomes current at this
    // clip's end at the soonest (under set_morph_wait: time_at_change).
    else if (n == 1 || (hold_ > 0.0f && time_at_change((double)(frames_ > frame_ ? frames_ - frame_ : 0) / (double)fps_) < hold_))
        next_cloud_ = cloud_;
    else do next_cloud_ = pick_model(); while (next_cloud_ == cloud_);
}

void FuryBackdrop::step(float dt)
{
    // The update (0xA35B0): +0xAC += dt (fadds, 0xA3600), its only use of dt.
    clock_ = fadds(clock_, dt);
    hold_clock_ += (double)dt;   // set_hold's, in double: the float clock drifts by hours
    // Its 16 bands (0x30FBBC(i) into +0x194..) and peaks (+0x1D4..): the
    // sound system's bands from before this frame's sound update, or the
    // pin's Music Pulse Base (g+0x50C, as the render stored it).
    for (int i = 0; i < 16; i++) bands_[i] = pinned_ ? kPulseBase : sound_[i];
    memcpy(sound_, sound_next_, sizeof sound_);
    fury_peak_update(peaks_, bands_, F(kFuryPeakDamp));
    if (*fx_.word == 0 && clock_ >= next_effect_) {
        // A sub-effect script out of 7 (0x7014E8), its timer at 0, and the
        // time of the next.
        fx_.word = kScripts[rand_.next() % 7];
        fx_.timer = 0;
        const int32_t r = rand_.next();
        next_effect_ = fmadds((float)(r % 8096), F(0x3a21e5b2), fadds(clock_, 1.0f));
    }
    const float frames = fmuls(fps_, duration_);
    if (fadds((float)frame_, 1.0f) >= frames) change_path();
    // The clip follows the frame rate: frames counted in the new rate.
    frame_ = (int)fdivs(fmuls(mode_fps_, (float)frame_), fps_);
    fps_ = mode_fps_;
    frames_ = (int)fmuls(fps_, duration_);
    // The clip frame stays when the byte g+0x44C or 0x75EC70 is set (0xA37E0,
    // 0xA3828). Neither is reachable on the menu: no byte store to g+0x44C
    // exists in the EBOOT (no stb with that displacement, no pointer to it:
    // a debug field like g+0x444 / +0x448); 0x75EC70 is the game's pause
    // byte, written by the race state's update (0x9E01C, OPD 0x70FD78; it
    // also stops the main loop's game clock, 0x11CC4). Both 0 over the port's
    // 300 s menu run (compare/port_run1/timeline). So always counted here.
    frame_++;

    // The render's pulse (0xA916C): three cosine eases through four levels.
    brightness_ = F(0x3f333333);   // 0.7
    if (tog_.start_pulse && pulse_frames_ > pulse_frame_) {
        pulse_frame_++;
        const float s = vmadd(clampf(fdivs((float)pulse_frame_, (float)pulse_frames_), 0.0f, 1.0f), 3.0f, 0.0f);
        float x, a, b;
        if (s <= 1.0f) { x = s; a = pulse_[0]; b = pulse_[1]; }
        else if (s <= 2.0f) { x = fsubs(s, 1.0f); a = pulse_[1]; b = pulse_[2]; }
        else { x = fsubs(s, 2.0f); a = pulse_[2]; b = pulse_[3]; }
        const float c = cosf(fmuls(x, F(0x40490fdb)));
        const float e = fmuls(fsubs(1.0f, c), 0.5f);
        brightness_ = fmadds(fmadds(a, fsubs(1.0f, e), fmuls(b, e)), F(0x3f266666), F(0x3f333333));
    }

    // The render's m (0xA6C1C..0xA6CFC) on this frame's peaks, and the glow
    // it gives against the last render's (0xA83B4).
    const float m = fury_glow_mean(peaks_);
    glow_ = fury_glow_color(m, tog_.glow_pulse ? glow_m_ : m);   // toggle off: never "rose", the floor
    glow_m_ = m;

    // The render's script step (0xA8F84), then the frontend's (0x6B504):
    // OnEnable's start effect.
    run_fx(fx_);
    run_fx(fe_);
}

void FuryBackdrop::set_start_state(int skip_rands, int clip_frame, int clock_frames)
{
    // The port's boot ran OnEnable's start effect on the boot screens, before
    // the widget's first update (menu_1.csv rows 185-199: script 1's draws);
    // its steps' rand() calls are inside the fitted skip.
    fe_ = FxSlot{};
    fe_.word = kNoScript;
    for (int i = 0; i < skip_rands; i++) rand_.next();
    if (clip_frame >= 0) frame_ = clip_frame;
    if (clock_frames > 0) {
        for (int i = 0; i < clock_frames; i++) clock_ = fadds(clock_, fdivs(1.0f, mode_fps_));
        next_effect_ = clock_;
    }
}

void FuryBackdrop::jump(int path, int frame)
{
    kind_ = kStatic;
    mode_ = 2;
    path_ = path;
    duration_ = env_->stat[path].duration;
    frames_ = (int)fmuls(fps_, duration_);
    frame_ = frame;
    pulse_frame_ = pulse_frames_;
    brightness_ = F(0x3f333333);
    settle_music();
}

void FuryBackdrop::settle_music()
{
    if (!pinned_) return;
    for (int i = 0; i < 16; i++) bands_[i] = peaks_[i] = kPulseBase;
    glow_m_ = fury_glow_mean(peaks_);
    glow_ = fury_glow_color(glow_m_, glow_m_);
}

void FuryBackdrop::jump(int kind, int path, int frame, int cloud, int next)
{
    kind_ = kind == kMorph || kind == kDynamic ? kind : kStatic;
    path_ = path;
    mode_ = path_mode(kind_, path);
    duration_ = path_duration(kind_, path);
    frames_ = (int)fmuls(fps_, duration_);
    frame_ = frame;
    cloud_ = cloud;
    if (next >= 0) next_cloud_ = next;
    pulse_frame_ = pulse_frames_;
    brightness_ = F(0x3f333333);
    settle_music();
}

float FuryBackdrop::music_pulse() const
{
    return fury_music_pulse(bands_ + 10, kPulseBase, kPulseFactor);
}

// ---- the music --------------------------------------------------------------
void FuryBandNormaliser::reset()
{
    for (int i = 0; i < 16; i++) floor_[i] = peak_[i] = 0.0f;
}

void FuryBandNormaliser::set_state(const float floor[16], const float peak[16])
{
    memcpy(floor_, floor, sizeof floor_);
    memcpy(peak_, peak, sizeof peak_);
}

// 0x313310..0x313480 (tools/eq_analyse.py norm_step): constants from the
// TOC (0x73732C -0x660C, -0x66AC) and the ceiling and span literals.
void FuryBandNormaliser::step(const float raw[16], float dt, float out[16])
{
    const float fall = fmuls(dt, F(0xbe4ccccd)), rise = fmuls(dt, F(0x3e4ccccd));   // dt * -0.2, dt * 0.2
    for (int i = 0; i < 16; i++) {
        const float r = fabsf(raw[i]);
        float p = peak_[i], fl = floor_[i];
        if (p > 0.0f) {
            const float q = fmadds(fsubs(p, fl), fall, p);
            p = q < 0.0f ? 0.0f : q;
        }
        const float ceil = fmuls(p, F(0x3f666666));   // 0.9
        if (!(fl > ceil)) {
            const float nf = fmadds(fsubs(p, fl), rise, fl);
            fl = fsubs(ceil, nf) >= 0.0f ? nf : ceil;
        }
        else fl = ceil;
        if (r > p) p = r;
        if (fl > r) fl = r;
        const float span = fsubs(p, fl);
        float x = 0.0f;
        if (span > F(0x322bcc77)) {   // 1e-8
            x = fdivs(fsubs(r, fl), span);
            x = fsubs(0.0f, x) >= 0.0f ? 0.0f : x;
            x = fsubs(1.0f, x) >= 0.0f ? x : 1.0f;
        }
        out[i] = x;
        floor_[i] = fl;
        peak_[i] = p;
    }
}

bool FuryMenuTheme::load(const std::string& path, std::string& err)
{
    t_.clear(); mag_.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { err = "cannot open " + path; return false; }
    char magic[8];
    uint32_t rows = 0, flags = 0;
    double period = 0, reserved = 0;
    bool ok = fread(magic, 8, 1, f) == 1 && !memcmp(magic, "FURYEQB1", 8) && fread(&rows, 4, 1, f) == 1 &&
              fread(&flags, 4, 1, f) == 1 && fread(&period, 8, 1, f) == 1 && fread(&reserved, 8, 1, f) == 1 &&
              rows > 0 && rows < (1u << 24) && period > 0;
    if (ok) {
        t_.resize(rows); mag_.resize((size_t)rows * 16);
        for (uint32_t i = 0; ok && i < rows; i++)
            ok = fread(&t_[i], 8, 1, f) == 1 && fread(&mag_[(size_t)i * 16], 4, 16, f) == 16 &&
                 (i == 0 || t_[i] >= t_[i - 1]);
    }
    fclose(f);
    if (!ok) { t_.clear(); mag_.clear(); err = path + ": not a FURYEQB1 table"; return false; }
    period_ = period;
    norm_.reset();
    return true;
}

// The last row with t_row <= t mod period (numpy searchsorted right, minus
// one, clipped to the table), as tools/eq_analyse.py's hold.
int FuryMenuTheme::row_at(double t) const
{
    double m = fmod(t, period_);
    if (m < 0) m += period_;
    int lo = 0, hi = (int)t_.size();   // first row with t_row > m
    while (lo < hi) { const int mid = (lo + hi) / 2; if (t_[mid] <= m) lo = mid + 1; else hi = mid; }
    return lo > 0 ? lo - 1 : 0;
}

void FuryMenuTheme::bands(double t, float dt, float out[16])
{
    norm_.step(block(row_at(t)), dt, out);
}

void fury_peak_update(float peaks[16], const float bands[16], float damp)
{
    for (int i = 0; i < 16; i++) {
        const float b = bands[i], p = peaks[i];
        if (!(b < p)) peaks[i] = b;
        else if (p > 0.0f) { const float q = fsubs(p, damp); peaks[i] = q < 0.0f ? 0.0f : q; }
        else if (p < 0.0f) peaks[i] = 0.0f;
    }
}

float fury_music_pulse(const float b[3], float base, float factor)
{
    const float sum = fadds(fadds(b[0], b[1]), b[2]);
    return fmadds(fmsubs(sum, F(0x3eaaaa3b), base), factor, 1.0f);
}

// ---- the frame clock and the band (fury_logic.h) ---------------------------
void FuryGameClock::tick_dt(float dt)
{
    // 0x45613C..0x456190: outside [0, 0.5] the dt is 1/60
    if (dt > 0.5f || dt < 0.0f) dt = F(0x3c888889);
    dt_ = dt;
    advance_to(t_ + (double)dt);   // fadd, double
}

void FuryGameClock::advance_to(double t)
{
    const double prev = t_;
    t_ = t;
    // 0x11C78..0x11CB0: frsp(T - T_prev); fsel >= 0 else 0; fsel: at least
    // 1/30 - dt >= 0 keeps it, else 1/30
    float f = (float)(t_ - prev);
    if (!(f >= 0.0f)) f = 0.0f;
    if (fsubs(f, F(0x3d088889)) >= 0.0f) f = F(0x3d088889);
    frame_dt_ = f;
}

void FuryGameClock::tick(int64_t ticks, double hz)
{
    // fcfid (ticks as a double), fmul by the float 1/frequency, frsp
    const float inv = (float)(1.0 / hz);
    tick_dt((float)((double)ticks * (double)inv));
}

void fury_band(double t, float y[3], float v[3])
{
    const float speed = F(0x3f19999a), h = F(0x3e4ccccd);   // 0x73B1B0, 0x73B1B4
    const float f1 = (float)fmod((double)speed * t, 2.0);  // fmul, fmod 0x42DF6C, frsp
    const float top = fsubs(1.0f, f1);                      // f31
    y[0] = top;
    y[1] = fsubs(top, h);                                   // f30
    y[2] = fmadds(h, -2.0f, top);                           // f28
    for (int i = 0; i < 3; i++) v[i] = fmadds(y[i], -0.5f, 0.5f);   // f27, f29, f26
}

// ---- the post chain's music-driven values (fury_logic.h) -------------------
float fury_glow_mean(const float peaks[16])
{
    return fmuls(fadds(fadds(peaks[10], peaks[11]), peaks[12]), F(0x3eaaaa3b));   // 0xA6C1C..0xA6CB8
}

uint32_t fury_glow_color(float m, float m_prev)
{
    // g+0x4F0, g+0x4E0 (ceiling), g+0x4D0 (floor), lanes R, G, B, A.
    static const float k[4] = { F(0x3c83126f), F(0x3c83126f), F(0x3c83126f), F(0x3e4ccccd) };   // 0.016 x3, 0.2
    static const float hi[4] = { F(0x3e19999a), F(0x3e19999a), F(0x3e19999a), 0.0f };          // 0.15
    static const float lo[4] = { F(0x3ca3d70a), F(0x3ca3d70a), F(0x3cbc6a7f), 0.0f };          // 0.02, 0.02, 0.023
    // fcmpu m, m_prev; ble: the attack (x 24, g+0x500) only when m rose (or
    // either is NaN: unordered does not take ble).
    const float x = m <= m_prev ? m : fmuls(24.0f, m);
    uint32_t byte[4];
    for (int i = 0; i < 4; i++) {
        float c = vmadd(k[i], x, 0.0f);
        c = c != c ? c : clampf(c, lo[i], hi[i]);    // vminfp, vmaxfp (a NaN stays)
        float b = vmadd(c, 255.0f, 0.0f);
        b = b != b ? b : clampf(b, 0.0f, 255.0f);
        // fctiwz: NaN gives 0x80000000; the low byte is taken (lbz 0x507).
        byte[i] = b != b ? 0u : (uint32_t)(int32_t)b & 0xFFu;
    }
    return byte[3] << 24 | byte[0] << 16 | byte[1] << 8 | byte[2];   // 0xA8444..0xA84B8
}

bool fury_wave_pivot(const float view[4][4], const float proj[4][4], const FuryCloudBox& box, const float peaks[16],
                     float pivot[2])
{
    // M = P V (0xA6C18..0xA6D20), column j over P's columns with V's column
    // j's lanes, k = 0..3 in order, each a vmaddfp.
    float M[4][4];
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            float t = vmadd(proj[0][i], view[j][0], 0.0f);
            t = vmadd(proj[1][i], view[j][1], t);
            t = vmadd(proj[2][i], view[j][2], t);
            M[j][i] = vmadd(proj[3][i], view[j][3], t);
        }
    // The box's centre (0xA8508..0xA854C: fadds, fmuls 0.5), w = 1.
    const float c[3] = { fmuls(fadds(box.min[0], box.max[0]), 0.5f), fmuls(fadds(box.min[1], box.max[1]), 0.5f),
                         fmuls(fadds(box.min[2], box.max[2]), 0.5f) };
    float clip[4];
    for (int i = 0; i < 4; i++)
        clip[i] = vmadd(M[3][i], 1.0f, vmadd(M[2][i], c[2], vmadd(M[1][i], c[1], vmadd(M[0][i], c[0], 0.0f))));
    const float w = clip[3];
    // fcmpu w, 0 (0xA859C): equal -> 0xA926C, ndc = (clip.x, clip.y) as they
    // are (0x3F0, 0x400 -> 0x420); greater -> 0xA9E8C; less or unordered
    // (NaN) -> 0xA85B8, the reciprocal of 0 - w and x, y negated.
    const bool zero = w == 0.0f, pos = w > 0.0f;
    // vrefp (the reference port and RPCS3: 1/x rounded) and one Newton step.
    const float a = pos ? w : 0.0f - w;   // vsubfp 0, w (0xA85B8)
    const float est = 1.0f / a;
    const float r = vmadd(vnmsub(est, a, 1.0f), est, est);
    for (int i = 0; i < 2; i++) {
        float ndc = zero ? clip[i] : vmadd(r, clip[i], 0.0f);
        if (!zero && !pos) ndc = vmadd(ndc, -1.0f, 0.0f);   // (-1, -1, 0, 0) at 0x3C0
        const float d = vmadd(peaks[13 + i], 2.0f, 0.0f) - 1.0f;   // vmaddfp 2, vsubfp 1 (0x61AED0)
        const float v = ndc + vmadd(d, F(0x3d4ccccd), 0.0f);        // 0.05, vaddfp
        pivot[i] = v != v ? v : clampf(v, -1.0f, 1.0f);           // vminfp 1, vmaxfp -1
    }
    return true;
}

void fury_wave_vertices(const float pivot[2], float out[16][8])
{
    const float px = pivot[0], py = pivot[1];
    const float ux = vmadd(px, 0.5f, 0.5f), uy = vmadd(py, -0.5f, 0.5f);   // 0xA8714: (0.5, -0.5), (0.5, 0.5)
    const float du = F(0x3b449ba6), dv = F(0x3ba3d70a);                   // g+0x504 0.003, g+0x508 0.005
    const float uyp = uy + fmuls(dv, 0.5f);                               // 0xA8920, vaddfp
    const float u1 = fsubs(1.0f, du), v1 = fadds(dv, 1.0f);               // 0.997, 1.005
    // (position x, y; texture u, v) in the order of the SetVertexData2f calls
    const float q[16][4] = {
        { -1, py, du, uyp }, { px, py, ux, uyp }, { px, 1, ux, dv }, { -1, 1, du, dv },
        { px, py, ux, uyp }, { 1, py, u1, uyp }, { 1, 1, u1, dv }, { px, 1, ux, dv },
        { -1, -1, du, v1 }, { px, -1, ux, v1 }, { px, py, ux, uyp }, { -1, py, du, uyp },
        { px, -1, ux, v1 }, { 1, -1, u1, v1 }, { 1, py, u1, uyp }, { px, py, ux, uyp } };
    for (int k = 0; k < 16; k++) {
        out[k][0] = q[k][0]; out[k][1] = q[k][1]; out[k][2] = 0.0f; out[k][3] = 1.0f;
        out[k][4] = q[k][2]; out[k][5] = q[k][3]; out[k][6] = 0.0f; out[k][7] = 1.0f;
    }
}

bool FuryBandFile::load(const std::string& path, std::string& err)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { err = "cannot open " + path; return false; }
    char magic[8] = {};
    const bool got = fread(magic, 8, 1, f) == 1;
    if (got && !memcmp(magic, "FURYEQB1", 8)) { fclose(f); return theme_.load(path, err); }
    if (!got || memcmp(magic, "EQFR0001", 8)) { fclose(f); err = path + ": neither FURYEQB1 nor EQFR0001"; return false; }
    unsigned char r[1040];
    while (fread(r, sizeof r, 1, f) == 1)
        for (int i = 0; i < 16; i++) {   // s+0x24 + 4i, big-endian, after the widget's 384 bytes
            const unsigned char* q = r + 24 + 384 + 0x24 + 4 * i;
            const uint32_t u = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
            rec_.push_back(F(u));
        }
    fclose(f);
    if (rec_.empty()) { err = path + ": no records"; return false; }
    return true;
}

bool FuryBandFile::bands(int i, double t, float dt, float out[16])
{
    if (theme_.loaded()) { theme_.bands(t, dt, out); return true; }
    const bool in = i >= 0 && (size_t)(i + 1) * 16 <= rec_.size();
    for (int k = 0; k < 16; k++) out[k] = in ? rec_[(size_t)i * 16 + k] : 0.0f;
    return in;
}

// ---- the constants --------------------------------------------------------
// The square root steps of vectormath (0x4504B4): vrsqrtefp, one Newton step.
static float rsqrt_step(float d)
{
    const float e = 1.0f / sqrtf(d);
    const float ee = vmadd(e, e, 0.0f), h = vmadd(e, 0.5f, 0.0f);
    return vmadd(vnmsub(d, ee, 1.0f), h, e);
}

static void normalize(float v[3])
{
    float sq[3];
    for (int i = 0; i < 3; i++) sq[i] = vmadd(v[i], v[i], 0.0f);
    const float r = rsqrt_step((sq[0] + sq[1]) + sq[2]);
    for (int i = 0; i < 3; i++) v[i] = vmadd(v[i], r, 0.0f);
}

// vectormath's cross: a * b.yzx, minus a.yzx * b fused, rotated back.
static void cross(const float a[3], const float b[3], float out[3])
{
    float t[3];
    for (int i = 0; i < 3; i++) t[i] = vnmsub(a[(i + 1) % 3], b[i], vmadd(a[i], b[(i + 1) % 3], 0.0f));
    for (int i = 0; i < 3; i++) out[i] = t[(i + 1) % 3];
}

// The length the cameras test (0xABE04..0xABE38): d2 = (x^2 + y^2) + z^2
// (vmaddfp, rotated vaddfp), len = d2 * (vrsqrtefp(d2) refined once), 0
// unless d2 > FLT_MIN (vcmpgtfp with 0x00800000, vsel).
static float cam_length(const float v[3])
{
    float sq[3];
    for (int i = 0; i < 3; i++) sq[i] = vmadd(v[i], v[i], 0.0f);
    const float d2 = (sq[0] + sq[1]) + sq[2];
    if (!(d2 > F(0x00800000))) return 0.0f;
    return vmadd(rsqrt_step(d2), d2, 0.0f);
}

// The cameras' guards before lookAt (static 0xABE40..0xABEBC and 0xABF58 /
// 0xABF8C; morph 0xAC3C8 the same; dynamic 0xAC204..0xAC284, 0xAC318,
// 0xAC320): d = eye - target; if its length is below 0.01 (fcmpu, blt) the
// target becomes eye + (0.01, 0.01, 0.01); then, with the same d (not
// recomputed), if |up x d| (vectormath's cross, up (0, 1, 0)) is below
// 0.01, up becomes (1, 0, 0). No shipped path comes near either: over s in
// [0, 1] of the 29 paths and sections with a duration, the least
// |eye - target| is 1.07 and the least |up x d| 1.06 (both morphPaths[1];
// fury.envsettings, the segments' minima in closed form).
static void cam_guard(const float eye[3], float target[3], float up[3])
{
    float d[3];
    for (int i = 0; i < 3; i++) d[i] = eye[i] - target[i];
    if (cam_length(d) < F(0x3c23d70a))
        for (int i = 0; i < 3; i++) target[i] = eye[i] + F(0x3c23d70a);
    float c[3];
    cross(up, d, c);
    if (cam_length(c) < F(0x3c23d70a)) { up[0] = 1.0f; up[1] = 0.0f; up[2] = 0.0f; }
}

// Matrix4::lookAt (0x4504B4), columns into c[0..3].
static void look_at(const float eye[3], const float target[3], const float up[3], float c[4][4])
{
    float z[3], x[3], y[3];
    for (int i = 0; i < 3; i++) z[i] = eye[i] - target[i];
    normalize(z);
    cross(up, z, x);
    normalize(x);
    cross(z, x, y);
    for (int i = 0; i < 3; i++) { c[i][0] = x[i]; c[i][1] = y[i]; c[i][2] = z[i]; c[i][3] = 0.0f; }
    for (int k = 0; k < 4; k++) c[3][k] = 0.0f;
    for (int k = 0; k < 3; k++) {
        float t = vmadd(c[0][k], 0.0f - eye[0], 0.0f);
        t = vmadd(c[1][k], 0.0f - eye[1], t);
        c[3][k] = vmadd(c[2][k], 0.0f - eye[2], t);
    }
    c[3][3] = 1.0f;
}

// libm's tanf (0x43412C, Dinkumware; constants at TOC 0x73732C): beyond
// +-40.7 fmodf by 2 pi; quadrant q = int(x 2/pi +- 0.5); r = x - q pi/2 in two
// fused steps; below 2^-12 r itself, else r (1 - 0.0957823 g) /
// (1 + g (0.00970994 g - 0.429116)), g = r^2; odd q: -1/tan. Differs from the
// host's tanf in about a third of [2^-11, pi/2), e.g. at fovy 25, 45, 70, 80.
static float ppc_tanf(float x)
{
    if (x == 0.0f || x != x) return x;
    if (std::isinf(x)) return F(0x7fc00000);
    if ((double)x < -40.7 || (double)x > 40.7) x = (float)fmod((double)x, (double)F(0x40c90fdb));
    const float g = fmuls(x, F(0x3f22f983));                         // 2/pi
    const int q = (int)(g > 0.0f ? fadds(g, 0.5f) : fsubs(g, 0.5f));   // fctiwz
    const float xn = (float)q;
    const float r = fmadds(xn, F(0xb3a22169), fmadds(xn, F(0xbfc90fda), x));   // pi/2 in two parts
    const float eps = F(0x39800000);   // 2^-12
    if (-eps < r && r < eps) return q & 1 ? fdivs(-1.0f, r) : r;
    const float gg = fmuls(r, r);
    const float den = fmadds(gg, fmsubs(gg, F(0x3c1f166d), F(0x3edbb51e)), 1.0f);
    const float num = fmadds(fmuls(r, gg), F(0xbdc42983), r);
    return q & 1 ? fdivs(-den, num) : fdivs(num, den);
}

// Matrix4::perspective (0x4503A4), columns into c[0..3]. `game_tanf`: libm's
// tanf as the game has it (ppc_tanf, the default); else the host's, which
// mode 2 used until 11-26 (equal at fovy 30, the static capture's; not at 25,
// static path 4's).
static void perspective(float fovy_rad, float aspect, float n, float f, float c[4][4], bool game_tanf)
{
    memset(c, 0, 16 * sizeof(float));
    const float t = game_tanf ? ppc_tanf(fmuls(fovy_rad, 0.5f)) : tanf(fmuls(fovy_rad, 0.5f));
    const float nf = fsubs(n, f);
    const float p11 = fdivs(1.0f, t);
    c[0][0] = fdivs(p11, aspect);
    c[1][1] = p11;
    c[2][2] = fdivs(fadds(n, f), nf);
    c[2][3] = -1.0f;
    c[3][2] = fdivs(fmuls(f, fadds(n, n)), nf);
}

// A dynamic path's section at t seconds as its getters pick it (fovy
// 0xABC0C, pointSize 0xABB14, dof 0xABA40, fog 0xAB96C): the first whose
// running sum of durations reaches t; past the end, section 0.
static int dyn_section(const FuryDynPath& d, float t)
{
    const FuryPath* s = d.sec;
    if (t <= s[0].duration) return 0;
    float e = fadds(s[0].duration, s[1].duration);
    if (t <= e) return 1;
    e = fadds(e, s[2].duration);
    if (t <= e) return 2;
    e = fadds(s[3].duration, e);
    return e < t ? 0 : 3;
}

// A dynamic path's camera (0xABF94): the section by the running sum of its
// durations, each at least 0.1 (fsel), s = (t - section start) / duration;
// past the end, section 0 with s = t / its own duration. Then the static
// camera's lerps.
static void dyn_camera(const FuryDynPath& d, float t, float eye[3], float target[3])
{
    const float lo = F(0x3dcccccd);   // 0.1
    auto at_least = [&](float x) { return fsubs(x, lo) >= 0.0f ? x : lo; };
    const FuryPath* s = d.sec;
    int i = 0;
    float begin = 0.0f, len = at_least(s[0].duration), sp;
    bool past = false;
    if (!(len >= t)) {
        const float c1 = at_least(s[1].duration), e1 = fadds(len, c1);
        if (t <= e1) { i = 1; begin = len; len = c1; }
        else {
            const float c2 = at_least(s[2].duration), e2 = fadds(e1, c2);
            if (t <= e2) { i = 2; begin = e1; len = c2; }
            else {
                const float c3 = at_least(s[3].duration), e3 = fadds(c3, e2);
                if (e3 >= t) { i = 3; begin = e2; len = c3; }
                else past = true;
            }
        }
    }
    if (!past) {
        sp = fdivs(fsubs(t, begin), len);
        if (sp == -1.0f) past = true;   // 0xAC3A0: s of exactly -1 takes the past-the-end branch
    }
    if (past) { i = 0; sp = fdivs(t, s[0].duration); }
    const FuryPath& p = s[i];
    for (int k = 0; k < 3; k++) {
        eye[k] = vmadd(p.end[k] - p.start[k], sp, p.start[k]);
        target[k] = vmadd(p.focus_end[k] - p.focus_start[k], sp, p.focus_start[k]);
    }
}

const FuryPath& FuryBackdrop::camera(float view[4][4], float proj[4][4]) const
{
    // Toggle camera_motion off: the shot held at its start (t = 0).
    const float sec = tog_.camera_motion ? fdivs((float)frame_, fps_) : 0.0f;   // PointCloud_Prepare: clip+0x20

    // The shot at `sec` (the render, 0xA6994..0xA731C): its camera (vtable
    // +0x28), fovy (+0x1C), pointSize (+0x20), dof (+0x10) and fog (+0x14).
    // Static (0xABD04) and morph (0xAC3C8) cameras are the same straight lerps
    // over the path's duration; a dynamic path's are per section.
    const FuryPath* sp;
    float eye[3], target[3];
    if (kind_ == kDynamic) {
        const FuryDynPath& d = env_->dyn[path_];
        sp = &d.sec[dyn_section(d, sec)];
        dyn_camera(d, sec, eye, target);
    }
    else {
        sp = kind_ == kMorph ? &env_->morph[path_] : &env_->stat[path_];
        const float s = fdivs(sec, fsubs(sp->duration, F(0x3dcccccd)) >= 0.0f ? sp->duration : F(0x3dcccccd));
        for (int i = 0; i < 3; i++) {
            eye[i] = vmadd(sp->end[i] - sp->start[i], s, sp->start[i]);
            target[i] = vmadd(sp->focus_end[i] - sp->focus_start[i], s, sp->focus_start[i]);
        }
    }
    // computed here, kept for wave_pivot (the render's same camera), then
    // copied out (view, proj may be the player's mapped constants)
    float up[3] = { 0.0f, 1.0f, 0.0f };
    cam_guard(eye, target, up);
    look_at(eye, target, up, cam_view_);
    perspective(fmuls(sp->fovy, F(0x3c8efa34)), F(0x3fe38e39), F(0x3ba3d70a), 50.0f, cam_proj_,   // 16/9, 0.005..50
                game_tanf_ || kind_ != kStatic);
    if (view != cam_view_) memcpy(view, cam_view_, sizeof cam_view_);
    if (proj != cam_proj_) memcpy(proj, cam_proj_, sizeof cam_proj_);
    cam_key_[0] = kind_; cam_key_[1] = path_; cam_key_[2] = frame_; cam_key_[3] = (int)fps_;
    cam_valid_ = true;
    return *sp;
}

bool FuryBackdrop::wave_pivot(float pivot[2]) const
{
    if (!env_ || !boxes_ || cloud_ < 0 || cloud_ >= nboxes_ || !boxes_[cloud_].valid) return false;
    // The camera particle_constants computed for this state, else anew.
    const int key[4] = { kind_, path_, frame_, (int)fps_ };
    if (!cam_valid_ || memcmp(key, cam_key_, sizeof key)) {
        float view[4][4], proj[4][4];
        camera(view, proj);
    }
    if (tog_.wave) return fury_wave_pivot(cam_view_, cam_proj_, boxes_[cloud_], peaks_, pivot);
    // Toggle off: peaks 13, 14 at 0.5, so the music's offset (2p - 1) 0.05 is 0.
    float peaks[16];
    memcpy(peaks, peaks_, sizeof peaks);
    peaks[13] = peaks[14] = 0.5f;
    return fury_wave_pivot(cam_view_, cam_proj_, boxes_[cloud_], peaks, pivot);
}

void FuryBackdrop::particle_constants(float c[512][4]) const
{
    const float sec = fdivs((float)frame_, fps_);   // PointCloud_Prepare: clip+0x20
    const FuryPath& p = camera(&c[256], &c[260]);

    // The render's levels (0xA7980): resolution, music, brightness.
    const float h = (float)height_;
    const float res = clampf(fmsubs(h, F(0x3ac49ba6), F(0x3f1eb852)), 0.0f, 4.0f);   // 0.0015 h - 0.62
    const float size = clampf(fmadds(h, F(0xba98ead7), F(0x4010a3d8)), 0.5f, 2.5f);    // 2.26 - 0.0011667 h
    // musicPulse from the widget's bands 10-12 (+0x1BC..+0x1C4); pinned, all
    // three at Music Pulse Base.
    // Toggle particle_pulse off: the pin's value (bands 10-12 at the base).
    static const float kPinBands[3] = { kPulseBase, kPulseBase, kPulseBase };
    const float pulse = tog_.particle_pulse ? music_pulse() : fury_music_pulse(kPinBands, kPulseBase, kPulseFactor);
    auto colour = [&](float pc) { return vmadd(vmadd(vmadd(pc, brightness_, 0), pulse, 0), res, 0); };
    // Particle Colour and Particle Ramp Colour, or their replacements (FuryColours).
    const float* pc = particle_colour();
    const float* rc = ramp_colour();

    auto set = [&](int r, float x, float y, float z, float w) { c[r][0] = x; c[r][1] = y; c[r][2] = z; c[r][3] = w; };
    // Toggles fog and dof off (fury_logic.h FuryLogicToggles): fogFactors
    // (register fr) without fade or cull, dofFactors (dr) without the
    // out-of-focus growth.
    auto neutral = [&](int fr, int dr) {
        if (!tog_.fog) { c[fr][1] = 0.0f; c[fr][2] = -FLT_MAX; c[fr][3] = 1.0f; }
        if (!tog_.dof) c[dr][1] = 0.0f;
    };
    const float ramp = F(0x3e4ccccd);   // the ramp triple (vtable +0x18): 0.2, 10, 0.5 on every kind
    const float crf = fmadds(ramp, 100.0f, fdivs(fmuls(fmuls(ramp, -200.0f), sec), 10.0f));
    if (mode_ != 5 && mode_ != 9 && mode_ != 10 && mode_ != 11) {
        // RadioHead2_Update (0x144450). (Mode 0, RadioHead0, is no path's.)
        set(459, 0, 0, 0, 0);
        set(460, -p.fog_start, fdivs(-1.0f, p.fog_length), fsubs(-p.fog_start, p.fog_length), p.fog_exponent);
        set(461, -p.dof_start, fdivs(-1.0f, p.dof_strength), 24.0f, fdivs(1.0f, p.dof_factor));
        neutral(460, 461);
        set(462, fdivs(1.0f, fsubs(3.0f, 1.0f)), fdivs(1.0f, fsubs(1.0f, 3.0f)), 0, 0);
        set(463, vmadd(rc[0], res, 0), vmadd(rc[1], res, 0), vmadd(rc[2], res, 0), 0);
        // Toggle colour_ramp off: colourRamp 0 (the program adds it, times its
        // ramp term, to particleColour).
        if (!tog_.colour_ramp) set(463, 0, 0, 0, 0);
        set(464, 4.0f, -3.0f, 6.0f, 0);
        set(465, crf, F(0x3da3d70a), 0.5f, 0);
        set(466, fmuls(p.point_size, size), 0, 0, 0);
        set(467, colour(pc[0]), colour(pc[1]), colour(pc[2]), 0);
        return;
    }

    // Modes 5, 9, 10, 11: the mode's Prepare (5 0x148DF0, 9 0x14E8D8, 10
    // 0x13DBB8, 11 0x1400D8) fills a block its Update (0x1491E0, 0x14F890,
    // 0x13EB98, 0x1410B8) uploads as it is. From the clip as for mode 2, plus:
    //   time = fmod(frame K / frames, K) (PointCloud_Prepare, clip+0x1C;
    //     K from 0x73E0E0: 3 for mode 5, 2 for 9 and 10, 2.5 for 11);
    //   targetToSource = the clip's third matrix (+0xD0): the render's product
    //     of the cloud's own matrix, identity in every .points2;
    //   from the current cloud's box (+0x244): timeOffsetFactors, and center
    //     (9, 10, 11);
    //   constants: animationFactors, and mode 5's focusPoint and fuziness.
    static const FuryCloudBox kNoBox;
    const FuryCloudBox& box = boxes_ && cloud_ >= 0 && cloud_ < nboxes_ ? boxes_[cloud_] : kNoBox;
    const float K = mode_ == 5 ? 3.0f : mode_ == 11 ? 2.5f : 2.0f;
    const float frames = fmuls(fps_, duration_);   // clip+0x18 (PickPath)
    const float time = (float)fmod((double)fdivs(fmuls((float)frame_, K), frames), (double)K);   // fmodf 0x42E1A0
    const float mn = box.min[2], dz = fsubs(box.max[2], box.min[2]);
    float off_z, off_w;
    if (mode_ == 5) { off_z = fdivs(F(0xbfc00000), dz); off_w = fdivs(fmuls(mn, 1.5f), dz); }                 // -1.5, 1.5
    else if (mode_ == 11) { off_z = fdivs(0.5f, dz); off_w = fsubs(fdivs(fmuls(mn, 0.5f), dz), 0.5f); }
    else { off_z = fdivs(-0.5f, dz); off_w = fdivs(fmuls(mn, 0.5f), dz); }
    for (int r = 264; r < 268; r++) set(r, r == 264, r == 265, r == 266, r == 267);
    // the block in VP register order: fog, dof, depthFade, colourRamp,
    // colourRampFactors2, colourRampFactors, then the mode's own
    int r = mode_ == 5 ? 455 : 456;
    set(r++, -p.fog_start, fdivs(-1.0f, p.fog_length), fsubs(-p.fog_start, p.fog_length), p.fog_exponent);
    set(r++, -p.dof_start, fdivs(-1.0f, p.dof_strength), 24.0f, fdivs(1.0f, p.dof_factor));
    neutral(r - 2, r - 1);
    set(r++, fdivs(1.0f, fsubs(3.0f, 1.0f)), fdivs(1.0f, fsubs(1.0f, 3.0f)), 0, 0);
    set(r++, vmadd(rc[0], res, 0), vmadd(rc[1], res, 0), vmadd(rc[2], res, 0), 0);
    if (!tog_.colour_ramp) set(r - 1, 0, 0, 0, 0);   // c[459] (9-11), c[458] (5): as mode 2's c[463]
    set(r++, 4.0f, -3.0f, 6.0f, 0);
    set(r++, crf, F(0x3da3d70a), 0.5f, 0);
    if (mode_ == 5) {
        // vp_00747A80: spriteSizeMultiplier 461, animationFactors 462 (static
        // at 0xBB5890, set once to 5, 10, 20), focusPoint 463 (7, 0, 0),
        // fuziness 464 (0.05), timeOffsetFactors 465
        set(461, fmuls(p.point_size, size), 0, 0, 0);
        set(462, 5.0f, 10.0f, 20.0f, 0);
        set(463, 7.0f, 0, 0, 0);
        set(464, F(0x3d4ccccd), 0, 0, 0);
        set(465, 0, 0, off_z, off_w);
    }
    else {
        // vp_00745E00 / 0074AF80 / 0074A800: animationFactors 462 (9: 1, 20,
        // 10; 10: 1.5, 10, 10 and 11: 2, 12, 2, statics at 0xBB5720 and
        // 0xBB5760, set once), center 463 (the box's middle), timeOffsetFactors
        // 464, spriteSizeMultiplier 465
        if (mode_ == 9) set(462, 1.0f, 20.0f, 10.0f, 0);
        else if (mode_ == 10) set(462, 1.5f, 10.0f, 10.0f, 0);
        else set(462, 2.0f, 12.0f, 2.0f, 0);
        set(463, vmadd(box.min[0] + box.max[0], 0.5f, 0), vmadd(box.min[1] + box.max[1], 0.5f, 0),
            vmadd(box.min[2] + box.max[2], 0.5f, 0), 0);
        set(464, 0, 0, off_z, off_w);
        set(465, fmuls(p.point_size, size), 0, 0, 0);
    }
    set(466, colour(pc[0]), colour(pc[1]), colour(pc[2]), 0);
    set(467, time, 0, 0, 0);
}

// ---- the exposure (fury_logic.h) ------------------------------------------
void fury_exposure_rect(int w, int h, int& x, int& y, int& cols, int& rows)
{
    // The viewport rectangle (v27) is (1, 1, 0, 0) on the menu: the ladder
    // starts at the full target (0x40A0C..0x40AB8: trunc(size * 1 + 0)).
    int c = (int)vmadd((float)w, 1.0f, 0.0f), r = (int)vmadd((float)h, 1.0f, 0.0f);
    if (c != 1 && r != 1) {
        c /= 2; r /= 2;   // srawi / addze: toward zero
        for (;;) {        // one pass of c x r (0x40B08), then the next size (0x40E3C)
            int nc = c / 2, nr = r / 2;
            if (nc <= 0) nc = 1;
            if (nr <= 0) nr = 1;
            if (nc != 1) nc = (nc + 1) & ~1;
            if (nr != 1) nr = (nr + 1) & ~1;
            if (c == 1 || r == 1) break;   // cr3 / cr4 at 0x4107C: the pass just drawn
            c = nc; r = nr;
        }
    }
    cols = c; rows = r;
    // 0x41430..0x414A4, 0x41664..0x41714: ((size - 16) + 16 * 0) / size, the
    // texture's packed width and height (+0x38), times the target's size.
    const float fx = fdivs(fadds(fsubs((float)w, 16.0f), vmadd(0.0f, 16.0f, 0.0f)), (float)w);
    const float fy = fdivs(fadds(fsubs((float)h, 16.0f), vmadd(0.0f, 16.0f, 0.0f)), (float)h);
    x = (int)vmadd((float)w, fx, 0.0f);   // fctidz
    y = (int)vmadd((float)h, fy, 0.0f);
}

float FuryExposure::luma(const uint8_t* rgba, int cols, int rows, int row_bytes)
{
    const float k = F(0x3b808081);   // 1/255
    float sum[4] = { 0, 0, 0, 0 };   // v10 (0x416F4, zeroed at 0x1C0)
    for (int j = 0; j < rows; j++)
        for (int i = 0; i < cols; i++) {
            const uint8_t* p = rgba + (size_t)j * row_bytes + (size_t)i * 4;
            // 0x4175C..0x417D4: the word's bytes 16, 8, 0, 24 = R, G, B, A
            for (int c = 0; c < 4; c++) sum[c] = sum[c] + fmuls((float)p[c], k);   // vaddfp
        }
    // 0x4180C..0x41894: the count, vrefp (as the reference port's helper:
    // 1/n rounded) and one Newton step, the mean, the weights, the lanes.
    const float n = (float)(cols * rows);
    const float est = 1.0f / n;
    const float e = vnmsub(est, n, 1.0f), rcp = vmadd(e, est, est);
    const float w[4] = { F(0x3e99999a), F(0x3f170a3d), F(0x3de147ae), 0.0f };   // 0.3, 0.59, 0.11, 0
    float m[4];
    for (int c = 0; c < 4; c++) m[c] = vmadd(vmadd(rcp, sum[c], 0.0f), w[c], 0.0f);
    return ((m[0] + m[1]) + m[2]) + m[3];
}

// HDR and Bloom (fury_logic.h): rate 0.025, tone boost 20, darkening clamp 3,
// maximum brightness 4, bloom boost 8.75, frame contribution 1.
static const float kExpRate = F(0x3ccccccd), kExpBoost = 20.0f, kExpClamp = 3.0f, kExpMax = 4.0f,
                   kExpBloomBoost = 8.75f, kExpFrame = 1.0f, kExpFrameMul = 1.0f;

void FuryExposure::adapt(float luma)
{
    adapted_ = fmadds(kExpRate, fsubs(luma, adapted_), adapted_);   // 0x418C4, 0x418D0
}

static float fsel_min(float a, float lim) { return fsubs(a, lim) >= 0.0f ? lim : a; }   // fsubs, fsel

float FuryExposure::scale() const
{
    return fsubs(kExpMax, fsel_min(fmuls(kExpBoost, adapted_), kExpClamp));   // 0x686B0..0x686E0, 0x689D0
}

float FuryExposure::gate() const
{
    const float b = fmuls(kExpBloomBoost, F(0x3e800000));   // * 0.25 (0x41924)
    const float f = fsubs(1.0f, fsel_min(fmuls(adapted_, b), 1.0f));
    return fmuls(f, fmuls(kExpFrame, kExpFrameMul));          // 0x4196C; f28 = 0x68DE0's product
}

int FuryBackdrop::constant_registers(int out[32]) const
{
    int n = 0;
    const bool other = mode_ == 5 || mode_ == 9 || mode_ == 10 || mode_ == 11;
    for (int r = 256; r < (other ? 268 : 264); r++) out[n++] = r;
    for (int r = mode_ == 5 ? 455 : other ? 456 : 459; r < 468; r++) out[n++] = r;
    return n;
}
