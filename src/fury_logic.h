// The CPU side of BackgroundAnimFury (docs/background_logic.md), native:
// fury.envsettings, the game's rand(), init and OnEnable's draws, PickPath
// (static, morph and dynamic paths, the cloud changes), the update's clocks,
// the sub-effect scripts, the start-up brightness pulse and the particle
// program's constants for effect modes 2, 5, 9, 10 and 11
// (PointCloud_Prepare 0x135004 and the modes' Prepare/Update pairs). Float
// operations follow the game's instruction order
// and the PPU's rounding (fused multiply-adds rounded once), checked against
// the bits of an RPCS3 capture.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#ifndef _WIN32
#include <cstdio>
#endif

// A static or morph path, or one section of a dynamic path.
struct FuryPath {
    float point_size = 0, fovy = 0, duration = 0;
    float dof_start = 0, dof_strength = 0, dof_factor = 0;
    float fog_start = 0, fog_length = 0, fog_exponent = 0;
    float start[3]{}, end[3]{}, focus_start[3]{}, focus_end[3]{};
    int effect_mode = 2;
};

// A dynamic path (vtable 0x702F20): its effect mode and four sections, each
// a straight camera segment with its own settings.
struct FuryDynPath {
    int effect_mode = 5;
    FuryPath sec[4];
};

struct FuryEnv {
    float particle_colour[3]{}, ramp_colour[3]{};
    FuryPath stat[8], morph[8];
    FuryDynPath dyn[4];
    FuryEnv() { for (FuryPath& p : morph) p.effect_mode = 9; }   // the constructor's defaults
    // fury.envsettings (the game's text), or the derived file save() writes
    // (told by its first 8 bytes): "FURYENV" NUL, u32 version 1, u32 bytes,
    // then this struct as it is in memory (floats and ints, little-endian,
    // no padding), every value the logic reads and nothing else.
    bool load(const std::string& path, std::string& err);
    bool save(const std::string& path, std::string& err) const;
};

// The 19 clouds (g_FuryCloudNames, data/FE/Fury/<name>.points2), in the
// table's order, lower case. Init loads 12 of them by index into this table.
extern const char* const kFuryCloudNames[19];
// A cloud's bounding box, the .points2 header's +0x10 min and +0x1C max.
struct FuryCloudBox {
    float min[3]{}, max[3]{};
    bool valid = false;
};
// Reads the 19 headers from <dir>/<name>.points2; false if one is missing.
bool fury_load_cloud_boxes(const std::string& dir, FuryCloudBox out[19], std::string& err);
// One file's header (wide path): the box, and the count, stride and data
// offset checked against the file's size (stride 16, count >= 1, the
// records inside the file) and the box finite with min <= max on every axis
// and min < max on z (modes 5 and 11 divide by the z extent). False with err
// for a file that is no .points2.
bool fury_read_cloud_header(const std::wstring& path, FuryCloudBox& box, uint32_t& count, uint32_t& data, std::string& err);
#ifndef _WIN32
// Where there is no _wfopen (Android): the wide path as UTF-8, fopen'd.
std::FILE* fury_wfopen(const std::wstring& path, const char* mode);
#endif

// libc rand() of the EBOOT (0x3FD6B0): an LCG behind a 32-entry shuffle,
// 30-bit results.
class FuryRand {
public:
    void seed(uint32_t s) { s_ = s; init_ = false; }
    int32_t next();
private:
    uint32_t s_ = 1, y_ = 0, t_[32]{};
    bool init_ = false;
};

// The sub-effect scripts' draws (func_00046000, 0x7014E8): what opcode `op`
// draws after the 5 chain draws, and the strips of ops 0x26-0x45 as the game
// issues them (0x46B64 loop, func_00056668) into a W x H target.
struct FuryStrip {
    int x, y, w, h;      // cellGcmSetViewport(x, y, w, h), z 0..1
    float shift;         // the u offset, + on the first strip, then alternating
    float v[4][4];       // the quad, in the game's order: position x, y, texcoord u, v
};
int fury_fx_op_draws(int op);
// The strip count; fills `out` with up to `max` of them (out may be null).
int fury_fx_strips(int op, int W, int H, FuryStrip* out, int max);

// One opcode's draw that is not strips, for the step seed `seed` (the stored
// rand() value, 0x772190+0xA0) into a W x H target (pixels, as the runner's
// cellGcmSetViewport gets them):
//   kBlend  03-0B: one full-screen quad, colour (0, 0, 0, alpha) (0x55AB0,
//           0x56A38), blend SRC_ALPHA / ONE_MINUS_SRC_ALPHA; viewport the
//           runner's full one.
//   kLevel  0D-25: one quad sampling chain level `level` (0x447B0 -> 0x56B08;
//           640x360 >> level) in the viewport x, y, w, h. 0D-20 go through
//           func_000449BC: the level and the rectangle come from the seed.
//   kClear  0C: no draw; the colour target is cleared to 0 when 0x7A7C24 is
//           0 (0x47074). Not drawn here.
// `seed_after` is what the step leaves in 0x772190+0xA0 (0x449BC writes
// seed + 0xF9 back; read by nothing after it in the frame, as far as read).
struct FuryFxDraw {
    enum Kind { kNone, kBlend, kLevel, kClear, kStrips };
    int kind = kNone;
    float alpha = 0;            // kBlend: c[467].w
    int level = 0;              // kLevel: 1..5 (5: past the 5-level chain, op 21 or a seed hash <= 32)
    int x = 0, y = 0, w = 0, h = 0;   // the viewport the draw uses and leaves (kBlend, kLevel)
    int32_t seed_after = 0;
};
FuryFxDraw fury_fx_draw(int op, int32_t seed, int W, int H);

// The exposure: the front end's bloom chain (func_00040280, called by
// 0x68E48 / 0x68FD4) reads its luminance ladder back on the CPU and adapts;
// the resolve (func_000685A0) and the bloom gate take the adapted value.
//   ladder  (0x40A04..0x412C4) from the 0xdc target's size W x H at the
//           full viewport: (W/2, H/2), then each pass halved (truncating,
//           at least 1) and rounded up to even where not 1, until a pass of
//           width or height 1 is drawn; then one pass writes that pass's
//           size at (trunc(W * ((W - 16) / W)), trunc(H * ((H - 16) / H)))
//           of target 0xe0 (720p: 2x1 at 144,74 of 160x90; 1080p: 1x1 at
//           224,119 of 240x135). fury_exposure_rect gives that rectangle.
//   read    (0x41720..0x4189C) right after queuing the ladder, without a
//           wait: each pixel's bytes / 255 (fmuls by 0x3b808081) summed
//           per channel in float (vaddfp; rows, then columns), times the
//           refined reciprocal of the count (vrefp, one Newton step),
//           luma = ((0.3 R + 0.59 G) + 0.11 B) + 0 * A (vmaddfp, then the
//           lanes added in order).
//   adapt   (0x418C4) adapted += rate * (luma - adapted), fsubs then
//           fmadds; the state (0x771EC0 + 0x19C + 4 * viewport) is in .bss:
//           0 at boot. The chain returns it (0x73BB20 + 0x30).
//   gate    (0x4191C) draw 22's c[2..5].y = (1 - min(adapted * (bloom
//           boost * 0.25), 1)) * frame contribution (fmuls, fmuls, fsel,
//           fsubs, fmuls; the caller's 0x68DD8 multiplies the contribution
//           by *(0x73B1A8)).
//   scale   (0x68694, 0x689D0) draw 25's fc3 = maximum - min(boost *
//           adapted, clamp) (fmuls, fsel, fsubs).
// The settings are HDR and Bloom's of the front end's file (keys at
// 0x5270C8; data/fe/fe.fury.track.envsettings, a live read of
// the Main Menu's store): rate 0.025, boost 20, clamp 3, maximum 4, bloom
// boost 8.75, frame contribution 1 (the multiplier taken as 1).
void fury_exposure_rect(int w, int h, int& x, int& y, int& cols, int& rows);

class FuryExposure {
public:
    // The pixels read, as the target holds them: R, G, B, A bytes each.
    static float luma(const uint8_t* rgba, int cols, int rows, int row_bytes);
    void reset(float adapted = 0.0f) { adapted_ = adapted; }
    void adapt(float luma);
    float adapted() const { return adapted_; }
    float scale() const;   // draw 25 fc3
    float gate() const;    // draw 22 c[2..5].y
private:
    float adapted_ = 0.0f;
};

// ---- the music (docs/background_logic.md "Music: the bands") --------------
// The sound system's band normaliser (SoundSystem_UpdateBandLevels 0x3131B0,
// the 16-band loop 0x313310..0x313480; called from 0x307AD8 with a dt), per
// band: the peak falls toward the floor by (peak - floor) dt 0.2 (not below
// 0), the floor rises toward it by (peak - floor) dt 0.2 (not above 0.9
// peak), both widen to take |raw|, and the band is (|raw| - floor) / (peak -
// floor) clamped to 0..1, 0 when the span is <= 1e-8. State 0 at boot.
// tools/eq_analyse.py norm_step is the same model.
class FuryBandNormaliser {
public:
    void reset();
    void set_state(const float floor[16], const float peak[16]);
    // One update on the analyser's block `raw` (16 magnitudes): the bands
    // the sound system then holds at s+0x24 (GetBandLevel 0x30FBBC).
    void step(const float raw[16], float dt, float out[16]);
    const float* floor() const { return floor_; }
    const float* peak() const { return peak_; }
private:
    float floor_[16]{}, peak_[16]{};
};

// The Fury menu theme's analyser blocks, one loop recorded from RPCS3
// (GAME_DERIVED_do_not_share/eq/fury_menu_eq.bin, tools/eq_analyse.py table
// B: "FURYEQB1", u32 rows, u32 flags, f64 period, f64 reserved, then rows of
// f64 t + 16 f32 magnitudes, little-endian, t ascending in [0, period)).
// As a band source: the block a player t seconds into the music holds (the
// last row with t_row <= t mod period), through the normaliser.
class FuryMenuTheme {
public:
    bool load(const std::string& path, std::string& err);
    bool loaded() const { return !t_.empty(); }
    double period() const { return period_; }
    int rows() const { return (int)t_.size(); }
    int row_at(double t) const;
    const float* block(int row) const { return &mag_[(size_t)row * 16]; }
    // The sound update t seconds into the music, `dt` after the previous
    // one: the 16 bands (s+0x24) it leaves.
    void bands(double t, float dt, float out[16]);
    FuryBandNormaliser& normaliser() { return norm_; }
private:
    std::vector<double> t_;
    std::vector<float> mag_;
    double period_ = 0;
    FuryBandNormaliser norm_;
};

// The widget's peak update (0xA36A8..0xA38A4), per band: the band when it is
// not below the peak, else the peak minus `damp` (g+0x490, 0.02; fsubs)
// floored at 0 when the peak is above 0, else 0 when below, else kept.
void fury_peak_update(float peaks[16], const float bands[16], float damp);
constexpr uint32_t kFuryPeakDamp = 0x3ca3d70a;   // g+0x490, 0.02 (recorded)
// The render's musicPulse (0xA6D38..0xA6E18) from the widget's bands 10-12
// (+0x1BC..+0x1C4): fmadds(fmsubs((b10 + b11) + b12, 0x3EAAAA3B, base),
// factor, 1), base and factor from g+0x50C/+0x510.
float fury_music_pulse(const float b10_12[3], float base, float factor);

// ---- the frame clock and the smear band ------------------------------------
// The game's timer (the object at *(0x13748A8); its update 0x45610C runs once
// a frame): dt = frsp(double(timebase ticks since the last update) * (float)
// (1 / timebase frequency)) (0x456060 keeps the reciprocal as a float), 1/60
// (0x3C888889) when above 0.5 or below 0; +0x18 (double) += dt, +0x20 = dt.
// The main loop (0x11C30) then takes the frame's dt = frsp(T - T_prev),
// floored at 0 and capped at 1/30 (0x3D088889) (fsel, fsubs, fsel), and
// passes it to every updatable's vtable slot 3 (the task tree 0x2B2898): the
// sound system's update (0x307AA4, whose normaliser 0x3131B0 is called at
// 0x307AD4 with it) and, as recorded (tools: GAME_DERIVED.../capture/eq), the
// widget's update. T starts at 0 at the timer's creation (0x456060).
class FuryGameClock {
public:
    // One update, `ticks` of a counter running at `hz` since the last.
    void tick(int64_t ticks, double hz);
    // One update with a timer dt as given (headless runs: 1/60 = 0x3C888889).
    void tick_dt(float dt);
    double t() const { return t_; }          // +0x18
    float timer_dt() const { return dt_; }   // +0x20
    float frame_dt() const { return frame_dt_; }   // the main loop's, what the tree's updates get
    void set_t(double t) { t_ = t; }
    // T set to `t` by the timer, then the main loop's frame dt from the last
    // T (tick_dt's second half; tools: recorded timer values).
    void advance_to(double t);
private:
    double t_ = 0;
    float dt_ = 0, frame_dt_ = 0;
};

// The smear band (draw 6) at timer time T, as func_00044BD0 (called by the
// render at 0xA9E24, after the script step) emits it: top = fsubs(1,
// frsp(fmod(0.6 (0x73B1B0, f32) * T, 2.0))) (fmul in double, libm fmod
// 0x42DF6C), height h = 0.2 (0x73B1B4): middle fsubs(top, h), bottom
// fmadds(h, -2, top); texture v = fmadds(y, -0.5, 0.5) of each. y[0..2] =
// top, middle, bottom; v[0..2] likewise. The quads: (top, middle) and
// (bottom, middle), x -1 and 1, colour 1 at the outer edge, 0.3 / alpha 0 at
// the middle.
void fury_band(double t, float y[3], float v[3]);

// ---- the post chain's two music-driven values (the render, 0xA64BC) --------
// m, kept in g+0x1770 (g = 0xA80090, .bss: 0 at boot): each render stores
// fmuls((p10 + p11) + p12, 0x3EAAAA3B) of the widget's peaks 10-12 (+0x1FC..
// +0x204) at 0xA6CFC (0xA78B0 in the 4:3 branch), the previous value read
// first (0xA6CA4).
float fury_glow_mean(const float peaks[16]);
// Draw 3's blend colour, the "glow attack" (0xA83B4..0xA84C0), as
// cellGcmSetBlendColor (0x460778) gets it: A << 24 | R << 16 | G << 8 | B.
// x = fmuls(g+0x500 (24), m) when m > m_prev (fcmpu; ble skips), else m;
// per lane c = vmaxfp(vminfp(vmaddfp(g+0x4F0, x, 0), g+0x4E0), g+0x4D0),
// then fctiwz(vmaxfp(vminfp(vmaddfp(c, 255, 0), 255), 0)), its low byte.
// g+0x4F0 = (0.016, 0.016, 0.016, 0.2) (func_000A1F8C 0xA2B3C), ceiling
// g+0x4E0 = g+0x20 = (0.15, 0.15, 0.15, 0), floor g+0x4D0 = g+0x10 = (0.02,
// 0.02, 0.023, 0) (the static constructor 0xAA8B4; copied at 0xA6604 each
// render at 60 fps). So R = G = B = 5 unless m rose, then up to 38; A = 0.
uint32_t fury_glow_color(float m, float m_prev);
// Draw 4's pivot, the "wave" (0xA84E4..0xA8714): the current cloud's box
// centre c = ((min + max) * 0.5, 1) (fadds, fmuls; the cloud object +0x10
// min, +0x1C max) through M = P V (0xA6C18..0xA6D20: column j = vmaddfp over
// P's columns with V's column j's lanes, in order) as M c (vmaddfp, columns 0
// to 3); w = clip.w: w > 0 (0xA9E8C) ndc = clip * r, r = vrefp(w) and one
// Newton step; w < 0 (0xA85B8) the same with -w, then x, y negated; w == 0
// (0xA926C, fcmpu equal) ndc = (clip.x, clip.y) undivided; a NaN w (fcmpu
// unordered) takes the w < 0 branch. Then per lane x, y (peaks 13, 14):
// pivot = vmaxfp(vminfp(ndc + vmaddfp(2 p - 1, 0.05, 0), 1), -1). V, P: the
// camera's view and projection as columns (the particle program's c[256..259],
// c[260..263]). Always true (the bool is kept for callers).
bool fury_wave_pivot(const float view[4][4], const float proj[4][4], const struct FuryCloudBox& box,
                     const float peaks[16], float pivot[2]);
// Draw 4's 16 vertices (0xA8AA8..0xA8DB4, SetVertexData2f into attributes
// +0x17C position and +0x180 texture coordinate), as the record holds them:
// x, y, 0, 1, u, v, 0, 1 each. The pivot's texture coordinate is
// vmaddfp(pivot, (0.5, -0.5), (0.5, 0.5)) (0xA8714); four quads around it to
// the corners, inset by g+0x504 (0.003) in u and g+0x508 (0.005) in v (the
// pivot's v + 0.005 * 0.5).
void fury_wave_vertices(const float pivot[2], float out[16][8]);

// Verification (fury_logic, fury_frames --bands <file>): bands from a file,
// headless. A FURYEQB1 table plays as the wallpaper's menu theme does
// (FuryMenuTheme at the caller's t and dt); an eq_record.py frames.bin
// ("EQFR0001", 1040-byte records) gives record i's s+0x24 for call i, the
// recorded sound bands, which the widget then reads a frame late.
class FuryBandFile {
public:
    bool load(const std::string& path, std::string& err);
    bool is_table() const { return theme_.loaded(); }
    // Call i's bands; false (and zeros) past a frames file's end.
    bool bands(int i, double t, float dt, float out[16]);
private:
    FuryMenuTheme theme_;
    std::vector<float> rec_;   // frames.bin: 16 per record
};

// Effect toggles on the logic's side (settings.ini [effects]; FuryScene's
// FuryEffects carries them here). All true: the game's values and rand()
// order, bit for bit. Each off is a deliberate departure ("as is"):
//   particle_pulse  the particle colour's musicPulse held at the pin's value
//                   (bands 10-12 at Music Pulse Base: 0.9999928)
//   glow_pulse      draw 3's blend colour without the attack (x = m always:
//                   the floor, byte 5)
//   wave            draw 4's pivot without the music offset (peaks 13, 14
//                   taken as 0.5: the projected cloud centre)
//   start_pulse     OnEnable's brightness pulse not applied (0.7 from the
//                   first frame; its rand() calls are made as before)
//   colour_ramp     the particle program's colourRamp register (c[463]
//                   mode 2, c[459] modes 9-11, c[458] mode 5) 0: the ramp
//                   colour the program adds to particleColour is gone
//   camera_motion   every shot's camera held at its start (t = 0 for eye,
//                   target and a dynamic path's section); clips, cuts,
//                   clouds and the modes' time run as before
//   kinds           PickPath's kinds allowed, bit 0 static, 1 morph, 2
//                   dynamic (7 all; 0 taken as 7); a roll of a kind not
//                   allowed is rolled again (up to 64 rolls), so with all
//                   allowed the rand() order is the game's. Ignored when a
//                   kind is forced (force_kind 1..3).
//   fog, dof        the particle programs' fogFactors F and dofFactors D
//                   (mode 2 c[460], c[461]; 9, 10, 11 c[456], c[457]; 5
//                   c[455], c[456]) made neutral. All five programs end
//                   alike: with view z, f = saturate((z - F.x) F.y), alpha
//                   times 1 - exp2(log2(max(f, 1e-10)) F.w), and z < F.z
//                   (past the fog's end) moved to +1, behind the camera;
//                   the sprite size spriteSizeMultiplier times 1 +
//                   max(min((z - D.x) D.y, D.z), 0); D.w is read by none.
//                   fog off: F.y = 0, F.w = 1, F.z = -FLT_MAX (no fade, no
//                   cull: 1 - ~1e-10 rounds to 1.0f); dof off: D.y = 0 (every
//                   point at its in-focus size, the multiplier alone).
//                   Either changes the image only where the path's
//                   fogStart / dofStart lie within the cloud's depth. The
//                   game's starts: static 3-6 except paths 3 and 6 (20) and
//                   path 5's fog (20; its dof 10); dynamic fog 10 on path 0
//                   sections 0-1 and path 1 section 2, dof 11 on path 0
//                   section 1, 100 elsewhere; every morph path 100, so on
//                   morph shots off equals default.
// The particles' colours (settings.ini [colours]): what the particle programs
// take in place of the envsettings' Particle Colour P and Particle Ramp
// Colour R before the game's own factors (particleColour = colour *
// brightness * musicPulse * resScale, colourRamp = colour * resScale).
//   kGame    P and R as they are, read from the envsettings (the default;
//            the same reads as without this: bit for bit)
//   kHue     both turned by `hue` degrees in HSV: each colour's own hue plus
//            hue, its saturation kept, its value (max of R, G, B) the
//            game's times the per-hue factor below
//   kCustom  hue h[i] (degrees) and saturation s[i] (0..1) given, i = 0 the
//            particle colour, 1 the ramp colour; the value as for kHue.
//            h or s < 0: the game colour's own.
// The replacement's peak channel is the game colour's times a per-hue
// factor (fury_colours_resolve); the auto exposure levels the rest as it
// does for the game. HSV in double, each channel rounded to float once.
struct FuryColours {
    enum Mode { kGame = 0, kHue = 1, kCustom = 2 };
    int mode = kGame;
    float hue = 0.0f;
    float h[2] = { -1.0f, -1.0f }, s[2] = { -1.0f, -1.0f };
    bool operator==(const FuryColours& o) const
    {
        return mode == o.mode && hue == o.hue && h[0] == o.h[0] && h[1] == o.h[1] && s[0] == o.s[0] && s[1] == o.s[1];
    }
    bool operator!=(const FuryColours& o) const { return !(*this == o); }
    // "game", "hue:<degrees>", "custom:<h>/<s>/<h>/<s>" (particles, then
    // ramp) or "custom:#rrggbb/#rrggbb" (sRGB as a screen shows it, taken to
    // linear as the programs' colours are; then only hue and saturation
    // taken); false (and unchanged) when it is none of these.
    bool parse(const std::string& spec);
    std::string spec() const;
    // settings.ini [colours]:
    //   mode=game|hue|custom
    //   hue=<degrees>                      (kHue)
    //   particles=<hue> <saturation>       (kCustom; missing: the game colour's)
    //   ramp=<hue> <saturation>
    // One key as the file holds it; false for a key or value it does not take.
    bool set_ini(const std::string& key, const std::string& value);
    std::string ini_value(const std::string& key) const;   // as set_ini reads it back
    static const char* const kIniKeys[];   // mode, hue, particles, ramp
};
// HSV of an RGB triple (h in [0, 360), s, v = max channel; h = 0 for a grey,
// s = 0 for black), and back (h taken mod 360).
void fury_rgb_hsv(const float rgb[3], double& h, double& s, double& v);
void fury_hsv_rgb(double h, double s, double v, float out[3]);
// The two colours for `c` from the game's P and R (FuryEnv particle_colour,
// ramp_colour). In kHue and kCustom the value is not the game peak v alone
// but v * k(new) / k(game): k(h, s) = 1 + s (K(h) - 1), K a 12-point table
// over the hue (0, 30, .. 330 degrees, linear between, wrapping) that evens
// out the mean peak brightness the auto exposure leaves per hue (fitted on
// a sweep: fury_logic.cpp). The ratio is exactly 1 for the game colour's own
// hue and saturation, so hue shift 0 is the game's colours bit for bit.
// fury_colours_set_table (verification: fury_frames --colour-k) replaces K.
void fury_colours_set_table(const double k[12]);
const double* fury_colours_table();
void fury_colours_resolve(const FuryColours& c, const float P[3], const float R[3], float out_p[3], float out_r[3]);

struct FuryLogicToggles {
    bool particle_pulse = true, glow_pulse = true, wave = true, start_pulse = true, colour_ramp = true,
         camera_motion = true, fog = true, dof = true;
    int kinds = 7;
    FuryColours colours;   // not a toggle: the particles' colours (FuryColours)
};

class FuryBackdrop {
public:
    // Effect toggles (FuryLogicToggles); before start(), or between frames.
    // The colours (t.colours) take effect at the next particle_constants.
    void set_toggles(const FuryLogicToggles& t);
    const FuryLogicToggles& toggles() const { return tog_; }
    // The --fury-bg-seed seed (the TOC); the port's pinned runs use it.
    static constexpr uint32_t kPortSeed = 0x727408;
    // Path kinds, as PickPath (0xA2F24) numbers them.
    enum Kind { kStatic = 0, kMorph = 1, kDynamic = 2 };

    // The forced kind, g_FurySettings+0x448: 0 rolls rand() % 3 (the game's
    // default), 1 morph, 2 dynamic, 3 static (the default here, as
    // --fury-bg-pin). Set before start() to apply to the first path.
    void force_kind(int k) { forced_kind_ = k; }
    // The clouds' bounding boxes (19, kFuryCloudNames order, or the n of
    // set_models). Needed for the morph and dynamic modes' constants and the
    // wave; static paths do not read them.
    void set_clouds(const FuryCloudBox* boxes, int count = 19) { boxes_ = boxes; nboxes_ = boxes ? count : 0; }
    // The cloud table, before start(). 0 (the default): the game's, 12 of the
    // 19 picked by init (kFuryCloudNames indices). n >= 1 (the wallpaper's
    // model set): clouds 0..n-1 of set_clouds, every one equally likely:
    // init draws the current and the next as int(r n / 2^30) (r < 2^30,
    // exact in 64 bits), the next unlike the current; a cloud change draws a
    // new next the same way. With n == 1 the next is the current (no draw):
    // morph and dynamic paths go from the model to itself. The rand() stream
    // then differs from the game's after init (fewer calls).
    void set_models(int n) { models_ = n > 0 ? n : 0; }
    int models() const { return models_; }
    // Live, between frames, after the table changed to n clouds (a new model
    // set): the current and next cloud as given (indices into the new set),
    // or drawn as init draws them where -1.
    void retable(int n, int current, int next);
    // A minimum time a model stays current, in seconds of the update's clock
    // (the frames' dt, as the sub-effect clock: a paused wallpaper does not
    // count). 0 (the default): the game's, a new next at every cloud change.
    // T > 0: at a cloud change (PickPath, modes 5, 9, 10, 11) the next is
    // decided after the new path is picked: a next drawn now becomes current
    // at the following cloud change, no sooner than that path's end. If the
    // current model's time as current would then still be under T, the next
    // is the model itself (no draw: the transitions go from the model to
    // itself); else it is drawn as the game draws it. So a model is current
    // for at least T (to a frame's dt), and about T plus one cloud change
    // at most on average. T > 0 at start() also holds the first model
    // (init's draws are made all the same). Live, between frames; a next
    // drawn before is kept.
    void set_hold(float seconds) { hold_ = seconds > 0.0f ? seconds : 0.0f; }
    float hold() const { return hold_; }
    double current_since() const { return since_; }   // hold clock time the current model became current
    double hold_clock() const { return hold_clock_; }
    // A least time between morph shots, in seconds of the same clock as
    // set_hold's. A morph shot: a path whose effect mode needs a new cloud
    // (needs_new_cloud: 5, 9, 10, 11; the ship dissolves into the cloud and
    // morphs); it ends when PickPath runs after it. 0 (the default): the
    // game's. W > 0: while under W has passed since the last morph shot ended
    // (at start: since the first frame), PickPath takes no morph shot: its
    // loop as the game's (kind roll with the toggles' kinds, index, duration,
    // the 8 recent paths) with a morph shot rejected too; when 64 tries find
    // none, 64 more without the recent paths' rule but for the path just
    // shown (when two calm paths or more are allowed: no calm shot plays
    // twice in a row); when those find none either, the game's loop alone. When no kind allowed (forced, or the
    // toggles') gives a calm path, the game's pick at once. So the time from
    // a morph shot's end to the next one's start is at least W (to a frame's
    // dt), unless no calm path is allowed. W = 0 runs none of this: the
    // game's draws and values bit for bit. With set_hold: the hold's
    // estimate of the next cloud change (at a pick after a morph shot, and
    // in retable) takes the later of the clip's end and morph_end + W while
    // the wait is in force (a calm path allowed, the clip no morph shot), so
    // a held model is not kept a whole morph interval too long. Live,
    // between frames; the clock of the last morph's end runs at any W.
    void set_morph_wait(float seconds) { morph_wait_ = seconds > 0.0f ? seconds : 0.0f; }
    float morph_wait() const { return morph_wait_; }
    double morph_end() const { return morph_end_; }   // hold clock time the last morph shot ended
    // Verification (fury_logic --hold-stats): the picks whose first 64 tries
    // found nothing (the recent paths' rule dropped), and those whose second
    // 64 did not either (the game's pick taken while waiting).
    int wait_relaxed() const { return wait_relaxed_; }
    int wait_gave_up() const { return wait_gave_up_; }
    // PointCloud_ModeNeedsNewCloud (0x134FC0): the effect modes at whose
    // path's end PickPath changes the cloud.
    static bool needs_new_cloud(int mode) { return mode == 5 || mode == 9 || mode == 10 || mode == 11; }
    // A path's duration (s) and effect mode as PickPath takes them (kind
    // kStatic, kMorph, kDynamic; index 0..7, dynamic 0..3); start() first.
    float path_duration(int kind, int idx) const;
    int path_mode(int kind, int idx) const;
    // Verification (fury_logic --picks): the update's path change as step()
    // runs it when a clip ends (PickPath and the history), at once.
    void change_path();
    // Static paths' projection through the game's libm tanf (0x43412C) too,
    // as morph and dynamic paths always use it. Off: the host's tanf, as
    // static paths have had it (1 ulp apart at fovy 25, static path 4).
    void set_game_tanf(bool on) { game_tanf_ = on; }

    // OnEnable then init (both reseed, as the port's seed patch does), at a
    // display height of `height` lines.
    void start(const FuryEnv& env, uint32_t seed, int height = 720);
    // One game frame: the update then the render's share. The update's dt
    // (f1 of 0xA35B0, through its vtable slot 3 wrapper 0xA39EC) is the main
    // loop's frame dt (0x11C30: frsp(T - T_prev), floored at 0, capped at
    // 1/30; FuryGameClock::frame_dt), handed unchanged down the task tree
    // (0x2B2898, f31 to every child's slot 3). The update only adds it to the
    // sub-effect clock (+0xAC, 0xA3600); the clip counts frames. step()
    // pins it at 1/fps (the verification tools, the port's --fury-bg-pin).
    void step() { step(1.0f / mode_fps_); }
    void step(float dt);
    // 60, or 30 as the game's 30 fps mode: paths counted in 30ths, dt 1/30.
    void set_fps(int fps) { mode_fps_ = fps == 30 ? 30.0f : 60.0f; }
    // The sound system's 16 bands (s+0x24) as this frame's sound update
    // leaves them (FuryMenuTheme, music.h), or nullptr for the pin: every
    // band the widget reads at Music Pulse Base, as --fury-bg-pin feeds them.
    // The widget's update (step) reads the sound system before that update,
    // so it takes what the previous call gave (one frame late, as the game's
    // widget does); pinned, the base at once. Then the peak update;
    // musicPulse reads the widget's bands 10-12.
    void set_bands(const float* b16)
    {
        pinned_ = b16 == nullptr;
        for (int i = 0; b16 && i < 16; i++) sound_next_[i] = b16[i];
    }
    const float* widget_bands() const { return bands_; }   // +0x194
    const float* widget_peaks() const { return peaks_; }   // +0x1D4
    float music_pulse() const;                             // this frame's
    // This frame's render: m (g+0x1770) and draw 3's blend colour
    // (fury_glow_color); draw 4's pivot (fury_wave_pivot) from the camera,
    // the current cloud's box (set_clouds; false without them, or at w == 0)
    // and the peaks.
    float glow_mean() const { return glow_m_; }
    uint32_t glow_color() const { return glow_; }
    bool wave_pivot(float pivot[2]) const;
    // Put the clip at `frame` of static path `path`, the pulse over (tests).
    // Pinned, the music settled too: bands and peaks at Music Pulse Base, m
    // theirs and equal to the previous render's (so the glow at its floor),
    // as in the pinned captures.
    void jump(int path, int frame);
    // The same for path `path` of kind `kind`, with cloud `cloud` (an index
    // into kFuryCloudNames) as the current cloud (widget +0x244) and `next`
    // as the next (+0x248; -1 leaves it). The music as for jump(path, frame).
    void jump(int kind, int path, int frame, int cloud, int next = -1);
    // Verification only (fury_logic): after start(), before the first step,
    // skip `skip_rands` rand() calls, put the clip at `clip_frame` (if >= 0)
    // and run the sub-effect clock `clock_frames` frames ahead, the next
    // script due at once. Fitted start states, not the game's.
    void set_start_state(int skip_rands, int clip_frame, int clock_frames);

    // The particle program's constants for the current path's effect mode,
    // at the registers of the program that mode binds:
    //   2      vp_00749700: c[256..263] worldView, proj; c[459..467]
    //          musicMultiplier .. particleColour (only these are written)
    //   9      vp_00745E00 \  c[256..267] worldView, proj, targetToSource;
    //   10     vp_0074AF80  > c[456..467] fogFactors .. time
    //   11     vp_0074A800 /
    //   5      vp_00747A80: c[256..267]; c[455..467] fogFactors .. time
    // Modes 5, 9, 10, 11 read the current cloud's box (set_clouds).
    void particle_constants(float c[512][4]) const;
    // The registers particle_constants writes for the current mode, in
    // ascending order; returns the count.
    int constant_registers(int out[32]) const;

    int kind() const { return kind_; }        // Kind
    int mode() const { return mode_; }        // the clip's effect mode (+0x1660 [0])
    int cloud() const { return cloud_; }      // current cloud (+0x244), kFuryCloudNames index
    int next_cloud() const { return next_cloud_; }   // next cloud (+0x248)
    int path() const { return path_; }        // index into FuryEnv::stat, morph or dyn
    int frame() const { return frame_; }      // frames into the path (1 at its first render)
    int frames() const { return frames_; }
    float brightness() const { return brightness_; }
    // This frame's sub-effect step: the opcode run (0: none, or the frame the
    // script ran off its end), its seed (a rand() value), and the draws it
    // adds to the frame: 0 with no script, else 5 chain draws plus the op's.
    int fx_op() const { return fx_.op; }
    int32_t fx_seed() const { return fx_.seed; }
    int fx_draws() const { return fx_.draws; }
    // OnEnable's start effect (0xA1D40..0xA1D90): one of the 3 scripts at
    // 0x701504, picked by the sixth rand() of OnEnable (r % 3), put in the
    // frontend's slot (0x7A2D80+0x348, func_00064EB4), not the backdrop's.
    // The frontend's frame (0x6ABAC) runs it after the resolve (0x685A0), at
    // 0x6B504: func_00046000 with seed slot 1 (0x772494, last opcode
    // 0x73B1D0), on the display buffer at its full size (x 0, y 0, W, H of
    // the surface); so after the backdrop's own step in the rand() stream,
    // every frame until its 0. The same step as the backdrop's (run_fx).
    // In the captures the menu's draws come between the resolve and its
    // chain. Drawn by FuryScene (draw_start_fx) on records that hold it.
    // On by default (start()); off: the slot empty, as the port's boot
    // leaves it by the widget's first update (its steps ran on the boot
    // screens: baseline_20261102/menu_1.csv rows 185-199).
    void set_start_fx(bool on) { start_fx_on_ = on; }
    int start_fx_op() const { return fe_.op; }
    int32_t start_fx_seed() const { return fe_.seed; }
    int start_fx_draws() const { return fe_.draws; }
    int start_fx_script() const { return start_script_; }   // 0..2, -1 none

    // The particle and ramp colours particle_constants uses (FuryColours):
    // the envsettings' own in kGame.
    const float* particle_colour() const { return tog_.colours.mode == FuryColours::kGame && env_ ? env_->particle_colour : col_[0]; }
    const float* ramp_colour() const { return tog_.colours.mode == FuryColours::kGame && env_ ? env_->ramp_colour : col_[1]; }

private:
    FuryLogicToggles tog_;
    const FuryEnv* env_ = nullptr;
    float col_[2][3]{};   // fury_colours_resolve of tog_.colours (set_toggles, start)
    void resolve_colours();
    const FuryCloudBox* boxes_ = nullptr;
    int nboxes_ = 0;
    int models_ = 0;   // set_models: 0 the game's table
    float hold_ = 0.0f;                  // set_hold
    double hold_clock_ = 0, since_ = 0;  // the update's dt summed in double; when the current model became current
    float morph_wait_ = 0.0f;            // set_morph_wait
    double morph_end_ = 0;               // hold clock time the last morph shot ended
    int wait_relaxed_ = 0, wait_gave_up_ = 0;
    int pick_model();  // int(r n / 2^30), n = models_
    void draw_next();  // PickPath's new next
    FuryRand rand_;
    int height_ = 720;
    int forced_kind_ = 3;
    bool game_tanf_ = true;
    // the cloud table (widget +0x214, 12 kFuryCloudNames indices; unused
    // with set_models) and the current and next cloud (+0x244, +0x248)
    int table_[12]{}, cloud_ = 0, next_cloud_ = 0;
    // the path clip (widget +0x1660): kind and index of the path object,
    // the effect mode ([0]), frame ([8]), duration, fps, frames
    int kind_ = kStatic, path_ = 0, mode_ = 2, frame_ = 0, frames_ = 0;
    float duration_ = 0, fps_ = 60, mode_fps_ = 60;
    // the recent paths (+0xD0..), as kind * 8 + index
    int hist_[8]{}, nhist_ = 0;
    // the sub-effect timer (g_FurySettings +0x16E0..+0x16E8, widget +0xAC)
    float clock_ = 0, next_effect_ = 0;
    // A script slot of func_00046000: word pointer and step timer (the
    // slot's +0, +4: g+0x16E0 for the backdrop, 0x7A2D80+0x348 for the
    // frontend), the last opcode (0x73B1B0+0x1C + 4 slot, for word 2) and
    // the step's seed (0x772190+0x300 + 4 slot, copied to +0xA0 each step);
    // this frame's opcode, seed and draws.
    struct FxSlot {
        const uint32_t* word = nullptr;
        float timer = 0;
        int last_op = 0, op = 0, draws = 0;
        int32_t stored_seed = 0, seed = 0;
    };
    FxSlot fx_, fe_;   // seed slots 0 (the backdrop's) and 1 (the frontend's)
    bool start_fx_on_ = true;
    int start_script_ = -1;
    // the OnEnable pulse (widget +0x1664)
    int pulse_frame_ = 0, pulse_frames_ = 0;
    float pulse_[4]{};
    float brightness_ = 0.7f;
    // the widget's bands and peaks (+0x194, +0x1D4); the sound system's
    // bands as the widget's next update reads them, and as the last
    // set_bands left them
    float bands_[16]{}, peaks_[16]{}, sound_[16]{}, sound_next_[16]{};
    bool pinned_ = true;
    // the render's m (g+0x1770) and the blend colour it gave
    float glow_m_ = 0;
    uint32_t glow_ = 0;

    int pick_path();
    void settle_music();
    // The shot's camera at the clip's frame (the render, 0xA6994..0xA6C14):
    // view and projection as columns; the path or section it reads.
    const FuryPath& camera(float view[4][4], float proj[4][4]) const;
    // the last camera() and the state it was for (kind, path, frame, fps)
    mutable float cam_view_[4][4]{}, cam_proj_[4][4]{};
    mutable int cam_key_[4]{};
    mutable bool cam_valid_ = false;
    void run_fx(FxSlot& s);
    int calm_paths() const;   // set_morph_wait: the allowed paths that are no morph shot
    double time_at_change(double to_end) const;   // set_hold: time as current at the next cloud change, at the soonest
};
