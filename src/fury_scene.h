// The pinned static frame (GAME_DERIVED_do_not_share/pin/static.frame.rec,
// draws 1-25; or pin1080/static, the game's 1080p frame) animated by
// FuryBackdrop: what changes from frame to frame in that recording, and where.
//   draw 1   the particle program's constants (fury_logic)
//   draw 3   the glow's blend constants (one of kGlowChoices command buffers)
//   draw 4   the wave's vertices (its pivot)
//   draw 6   the smear band's quads: their height moves with real time
//   draw 22  the bloom gate's c[2..5].y and
//   draw 25  the final composite's exposure scale (fc3), from the exposure
//            (FuryExposure) adapted on the luma of draw 21's target as the
//            last frame left it (Player::Read)
//   carry    the game's two ping-pong pairs, which the recording holds in
//            one frame's roles: the glow pair 0x05EF0000/0x05FE0000 (draw 3
//            adds onto last frame's wave output, draw 4 waves into the other)
//            and the bloom history 0x022C0000/0x02300000 (720p draw 12, 1080p
//            draw 11, blends last frame's into the new one; found by shape)
// 720p and 1080p frames have the same 51 draws (25 background) in the same
// roles but for the ladder between the composite and draw 22 (720p: a
// 1280x720 copy, then 640x360, 320x180, 9 blur passes at 160x90; 1080p: no
// copy, 960x540, 480x270, 10 blur passes at 240x135) and the particle target
// (720p 2560x720 at 2x1 samples, 1080p a plain 1920x1080). The display height
// goes to the logic (resScale, sprite size), the display size to the
// sub-effect opcodes (their viewports).
//
// Sub-effects (prepare with fx): a record spliced by tools/rec_splice.py
// `alts` (GAME_DERIVED_do_not_share/fx/static_fx.frame.*; 1080p fx/modes_fx1080):
// after draw 5 the 5 chain draws (the composite copied to half its size, then
// halved four times: 640x360 .. 40x22, 1080p 960x540 .. 60x33), then
// alternatives, each one opcode family's draws as a capture recorded them:
//   strips   501 draws (pin/morph11, 1080p fx1080/op27; opcode 0x27): ops 0x26-0x45
//   blend    1 draw, c[467] = (0, 0, 0, alpha): ops 03-0B
//   level L  1 quad sampling chain level L (L = 1..4): ops 0D-20 (L from the
//            seed: 3 or 4) and 22-25
// in any number and order; the frame's own draws 6-51 follow. The chain and
// each alternative are a player segment: a frame draws the chain and the one
// alternative its step's opcode needs, its constants written from the logic
// (fury_fx_strips, fury_fx_draw), or none of them: no script, the closing
// frame, op 0C (a clear, not drawn), an opcode with no alternative in the
// record (level 5: op 21, or a 0D-20 seed whose hash is <= 32). The chain
// alone changes no pixel that is shown, so those frames skip it too.
//
// Clouds (load_clouds: the game's 19 and its 12-of-19 table; load_models: a
// model set of any size, every model equally likely, the wallpaper's): draw
// 1 drawn instanced from the .points2 clouds, any point counts (the draw
// takes min(A, B) points: fury_clouds.h),
// resident in GPU memory (Player::instance, fury_clouds.h), instead of the
// record's expanded vertices, which are then not kept. Cloud A (widget
// +0x244: attributes 0-2) and B (+0x248: attribute 5 in modes 5, 9, 10, 11;
// its count bounds the draw in every mode, static too) follow the logic's
// (FuryBackdrop::cloud, next_cloud) on every frame() with the logic, unless
// set_clouds fixed them. Before that, and on frames without the logic, the
// record's own pair, found by matching its vertices (pin/static: qirex_c1;
// static records carry no B, so B = A, the recorded count).
//
// Effect modes (the path's mode: 2 static; 9, 10, 11 morph; 5, 9 dynamic):
// each draws draw 1 with its own program and constant block. A record holds
// them as draw 1 (its own mode) and draw 1's variants (fury_rec.h
// REC_VARIANT_MARK, tools/rec_splice.py variants; GAME_DERIVED_do_not_share/
// fx/modes_fx: static_fx with the programs of pin/morph9, morph10, morph11 and
// dyn5). The scene tells the modes apart by c[462] of each recorded block
// (mode_tag; of two with one mode, the later: a variant before draw 1's own
// program), picks the variant of the logic's mode each frame and writes its
// constants there; a change of mode or clouds is one re-record of draw 1's
// command buffer (Player::select_instanced). start() refuses a forced kind
// whose paths reach a mode the record has no program for.
#pragma once
#include "fury_clouds.h"
#include "fury_logic.h"
#include "player.h"

#include <memory>

// The live path's upload ring (Player::load ring_bytes; freed after prepare):
// it wraps (Player::ring_alloc, the instance data's put()), so it only needs
// the largest single upload, a 1280x720 target seed (3.7 MB). 8 MB (32 until
// 11-28): less host memory while a scene is prepared (a rebuild's peak).
static constexpr VkDeviceSize kLiveRing = 8u << 20;

// Effect toggles (settings.ini: [effects] <key>=0|1; the glitch is the older
// [display] glitch). All on is the game's frame; each off is "as is". The
// logic's ones (FuryLogicToggles) go to FuryBackdrop; the others are the
// scene's. What each skips: FuryScene::prepare. Changed live:
//   FuryScene::update_effects, between frames: every key but the four
//     "shape" keys (glow, band, scanlines, bloom: shape_differs), whose
//     draws, carries and blend choices are fixed at prepare;
//   a shape key: a new player and scene prepared with it, then
//     FuryScene::adopt and Player::adopt_targets carry the old ones' state
//     (logic, exposure, the targets' contents) over, so the next frame is
//     the one a scene started with those keys would draw, given the same
//     history (the glow pair's and the trail's history are the old
//     settings': both fade within frames).
//   music          the bands from the source used at all (off: the pin, as
//                  [music] source=none) - the caller's
//   particle_pulse, glow_pulse, wave, start_pulse, colour_ramp, fog, dof, camera_motion,
//   paths_static, paths_morph, paths_dynamic   FuryLogicToggles
//   trail          draw 2's feedback (fc2, Feedback 0.647) 0 (draw 2 is a
//                  per-frame draw whatever the toggle)
//   glow          the halo: draws 3, 4 not drawn (their pair stays black)
//   band           draw 6 (the smear band) and its snapshot not drawn
//   scanlines      draw 7 not drawn
//   bloom          draws 11, 12 (bloom history), 22-24 (gate, blurs) not
//                  drawn; draw 25's bloom weight (fc2.x) 0 (the history is
//                  left out on its own too: keep_history)
//   exposure       adaptation not shown: draw 25 fc3 and draw 22 held at the
//                  record's (720p pin/static 3.33736; 1080p pin1080/static's);
//                  the read and the adaptation run on unseen (since 11-28,
//                  for a live change back)
//   glitch         the backdrop's scripts drawn (FuryScene::show_fx)
//   start_effect   OnEnable's start effect drawn (draw_start_fx; the logic
//                  steps it either way)
struct FuryEffects {
    bool music = true, particle_pulse = true, glow_pulse = true, wave = true, start_pulse = true, colour_ramp = true,
         fog = true, dof = true, camera_motion = true, paths_static = true, paths_morph = true, paths_dynamic = true,
         trail = true, glow = true, band = true, scanlines = true, bloom = true, exposure = true,
         glitch = true, start_effect = true;
    // [colours] (fury_logic.h FuryColours; default the game's): to the logic,
    // live in place (update_effects); not a key of kKeys.
    FuryColours colours;
    FuryLogicToggles logic() const
    {
        FuryLogicToggles t;
        t.colours = colours;
        t.particle_pulse = particle_pulse; t.glow_pulse = glow_pulse; t.wave = wave; t.start_pulse = start_pulse;
        t.colour_ramp = colour_ramp; t.camera_motion = camera_motion; t.fog = fog; t.dof = dof;
        t.kinds = (paths_static ? 1 : 0) | (paths_morph ? 2 : 0) | (paths_dynamic ? 4 : 0);
        return t;
    }
    // Sets the key `name` (as in settings.ini); false for an unknown key.
    bool set(const std::string& name, bool on);
    // The keys, in settings.ini order (the glitch's is [display]).
    static const char* const kKeys[];
    bool get(const std::string& name) const;
    // Reads [effects] (and [display] glitch, and [colours]) of an ini file;
    // missing keys keep their value. False when the file cannot be read.
    bool load_ini(const std::string& path);
};

class FuryScene {
public:
    static constexpr uint32_t kDraws = 25;       // the background of the 51-draw frame
    static constexpr uint32_t kBaseDraws = 51;   // the frame without sub-effect draws
    static constexpr uint32_t kFxFirst = 6, kFxChain = 5, kFxStrips = 501;

    // After Player::load, before prepare: draw 1 from the clouds in <dir>
    // (<name>.points2), instanced, with the game's table (12 of the 19).
    // Without it, the record's vertices.
    bool load_clouds(Player& player, const std::string& dir, std::string& err);
    // The same from a model set: `files` (any number, any point counts),
    // named `names` (UTF-8, for logs and adopt), the logic's table all of
    // them (FuryBackdrop::set_models). A file that is no .points2 is left
    // out with a line in `skipped`; false when none is left. When draw 1's
    // vertices are no model's of the set, the first selection is model 0.
    bool load_models(Player& player, const std::vector<std::wstring>& files, const std::vector<std::string>& names,
                     std::string& skipped, std::string& err);
    // The clouds loaded (their names: kFuryCloudNames, or load_models'),
    // a name's index (or "<index>"), -1 for none.
    int clouds() const { return (int)names_.size(); }
    const char* cloud_name(int i) const { return i >= 0 && i < (int)names_.size() ? names_[i].c_str() : "?"; }
    int cloud_index(const char* s) const;
    // After Player::load: prepares the player for the static frame, or with
    // fx for a spliced one (the layout above, read from the record).
    bool prepare(Player& player, bool fx, std::string& err);
    // Before prepare: the effect toggles (FuryEffects; default all on, the
    // game's frame). The logic's go to the logic at once; glitch and
    // start_effect set show_fx and draw_start_fx (either may be changed
    // later); the others shape prepare and start. music is the caller's.
    void set_effects(const FuryEffects& e);
    const FuryEffects& effects() const { return eff_; }
    // After start, between frames: the keys that need no new prepare, from
    // the next frame() (the logic's, trail, exposure); the shape keys keep
    // what prepare had. glitch and start_effect stay the caller's (show_fx,
    // draw_start_fx). Exposure off holds draw 25's fc3 and draw 22 at the
    // record's (or hold_exposure's fc3) while the adaptation runs on unseen,
    // so turning it on again continues where a scene that never held would be.
    void update_effects(const FuryEffects& e);
    // The keys whose change needs a new prepare (glow, band, scanlines, bloom).
    static bool shape_differs(const FuryEffects& a, const FuryEffects& b)
    {
        return a.glow != b.glow || a.band != b.band || a.scanlines != b.scanlines || a.bloom != b.bloom;
    }
    // After start (this scene's), between frames: the state of `old`, a
    // scene of the same record that has drawn frames: the logic (its
    // toggles then this scene's), the exposure, the wave and glow as last
    // drawn, the clouds' selection, show_fx and draw_start_fx. Then
    // Player::adopt_targets for the GPU's side. With load_models, `old` may
    // hold another set: the logic's table becomes this one's, the current
    // and next model kept (by name) where this set has them, else drawn
    // anew (FuryBackdrop::retable); a fixed pair (set_clouds) is dropped
    // unless both names are in this set.
    void adopt(const FuryScene& old);
    // The bloom history (720p draws 11-12, 1080p 10-11, and its carry):
    // Photo Mode's motion blur, weighed by draw 25's fc0.x, 0 at the menu.
    // prepare leaves it out whatever the toggles when the record shows it dead
    // (fc0.x 0, read by no other draw), unless keep_history(true) before
    // prepare (checks that want the captured frame drawn whole).
    // history_note: after prepare, one line saying which and why (a record
    // that fails the guard keeps it drawn).
    void keep_history(bool on) { keep_history_ = on; }
    // Before prepare: each strip run (501 draws, the backdrop's and the start
    // effect's) recorded as one render pass where Player::merge_runs's rule
    // holds (default on; off: a pass a draw, as before 12-03).
    void merge_strips(bool on) { merge_strips_ = on; }
    bool history_skipped() const { return history_skipped_; }
    const std::string& history_note() const { return history_note_; }
    // With clouds: the pair draw 1 reads (indices of the clouds loaded), from
    // the next frame on, and for good (the logic's clouds no longer
    // followed); call while no frame is in flight. A change costs a
    // re-record of draw 1's own command buffer, no upload.
    void set_clouds(int a, int b);
    int cloud_a() const { return cloud_a_; }
    int cloud_b() const { return cloud_b_; }
    int recorded_cloud_a() const { return rec_a_; }
    int recorded_cloud_b() const { return rec_b_; }   // -1: the record has no attribute 5
    bool instanced() const { return player_ != nullptr; }
    // Before start: PickPath's forced kind (FuryBackdrop::force_kind: 0 the
    // game's roll, 1 morph, 2 dynamic, 3 static, the default). check: start()
    // refuses a kind the record cannot play (can_play); off for a caller that
    // draws no frame() (the record's own values, or force_path).
    void set_kind(int forced, bool check = true) { kind_ = forced; check_kind_ = check; }
    // After prepare: whether the record has a program for every mode the
    // paths of `forced` reach (the logic's paths of that kind in env).
    bool can_play(const FuryEnv& env, int forced, std::string* missing = nullptr) const;
    bool start(Player& player, const FuryEnv& env, uint32_t seed, std::string& err);
    // One game frame; `seconds` is the game timer's T since start
    // (FuryGameClock::t, the band's clock: fury_band at the record's phase
    // plus it). The widget's update steps 1/fps (FuryBackdrop::step()), or
    // with `dt` the game's frame dt (FuryGameClock::frame_dt).
    void frame(double seconds) { frame_dt(seconds, false, 0.0f); }
    void frame(double seconds, float dt) { frame_dt(seconds, true, dt); }
    // After start: the record's band (draw 6: 8 positions' y, texture v) is
    // fury_band's at some T, bit for bit (the band's formula on the record).
    bool band_exact() const { return band_exact_; }
    double band_t0() const { return band_t0_; }
    // Without a step (fury_frames --at): the logic put at frame `frame` of
    // path `path` of kind `kind` (FuryBackdrop::jump) with clouds a (+0x244)
    // and b (+0x248), and draw 1 written from it: variant, clouds,
    // constants. The other per-frame draws keep what they hold (the
    // record's values before any frame()). False if the record has no
    // program for the path's mode.
    bool force_path(int kind, int path, int frame, int a, int b);
    // The variant draw 1 is drawn with, and its effect mode.
    int variant() const { return player_ ? (int)player_->variant() : 0; }
    int variant_mode() const { return var_mode_[variant()]; }
    int variants() const { return nvar_; }
    int mode_of_variant(int k) const { return k >= 0 && k < nvar_ ? var_mode_[k] : -1; }
    // Draw 1's vertex constants as the logic last wrote them (the variant
    // drawn; null before the first frame or force_path).
    const float (*particle_vs() const)[4] { return cur_particles_ ? cur_particles_->vs : nullptr; }
    // The c[462] value by which a recorded block's mode is known (the
    // constant its program reads there: 9, 10, 11, 5 animationFactors, 2 the
    // depthFade factors); false for other modes.
    static bool mode_tag(int mode, float out[4]);
    // Without the logic (fury_frames 0): this frame's sub-effect step is `op`
    // (0: none) with step seed `seed`. The recorded values elsewhere are kept.
    void force_fx(int op, int32_t seed) { set_fx(op, seed); }
    // Whether frame() draws the sub-effect (default on). Off, the logic still
    // runs the scripts but every frame is drawn as without a step: no segment,
    // the band's recorded viewport, so the static frame's pixels. Takes
    // effect at the next frame().
    void show_fx(bool on) { show_fx_ = on; }
    bool has_fx() const { return fx_; }   // prepared with fx: a spliced record
    // This frame's command buffers, to submit in order (Player::frame_commands);
    // `out` has room for Player::max_commands().
    uint32_t commands(const Player& player, VkCommandBuffer* out) const { return player.frame_commands(out, fx_mask_); }
    bool fx_on() const { return bd_mask_ != 0; }   // the backdrop's own script drawn this frame
    // What this frame drew after the chain: FuryFxDraw::kNone, kStrips,
    // kBlend or kLevel; and whether the step's opcode had a draw the record
    // has no alternative for (not drawn).
    int fx_drawn() const { return fx_drawn_; }
    bool fx_missing() const { return fx_missing_; }
    // OnEnable's start effect (FuryBackdrop::start_fx_op, the frontend's slot
    // run at 0x6B504 by func_00046000 on the display buffer after the resolve:
    // the same runner and opcodes as the backdrop's, its 5-draw chain copied
    // from draw 25's output, its opcode drawn into that output, no band
    // after). A record spliced with it (tools/rec_splice.py alts after the
    // last background draw; fx/modes_fx_start, modes_fx1080_start) holds its
    // chain and alternatives after draw 25. draw_start_fx: frame() draws it
    // (default off; the logic steps the slot either way). force_start_fx: this
    // frame's step without the logic (fury_frames 0). With the start effect
    // the frame's own draws 6..25 are a segment too, always drawn.
    bool has_start_fx() const { return start_extra_ != 0; }
    void draw_start_fx(bool on) { draw_start_ = on; }
    void force_start_fx(int op, int32_t seed) { set_start(op, seed); }
    bool start_fx_on() const { return st_mask_ != 0; }
    int start_fx_drawn() const { return st_drawn_; }
    bool start_fx_missing() const { return st_missing_; }

    FuryBackdrop& logic() { return logic_; }
    // After prepare: the display height the record was made at (720, 1080),
    // which the logic's levels take.
    int height() const { return height_; }
    // The exposure (fury_logic.h FuryExposure): after frame(), this frame's
    // draw 25 fc3, the luma read and the adapted value. Before start:
    //   hold_exposure: frame() keeps the record's fc3 and draw 22 (checks),
    //     or with fc3 > 0 that fc3 and the record's draw 22 (the build
    //     before the adaptation held 3.61 at 720p so);
    //   set_adapted0: the adapted value at start (default 0, the game's .bss).
    float exposure() const { return exposure_; }
    float exposure_luma() const { return luma_; }
    float exposure_adapted() const { return expo_.adapted(); }
    float exposure_gate() const { return gate_ ? gate_->ps[2][1] : 0.0f; }
    void hold_exposure(bool on, float fc3 = 0) { hold_exposure_ = on; hold_fc3_ = fc3; }
    // The luma of the read as it stands (after a frame's fence: what the
    // next frame() reads).
    float read_luma() const
    {
        return reader_ && read_cols_ ? FuryExposure::luma(reader_->read_data(0), read_cols_, read_rows_, read_cols_ * 4) : 0.0f;
    }
    void set_adapted0(float a) { adapted0_ = a; }
    // The glow (draw 3's blend colour, the game's "attack") and the wave
    // (draw 4's pivot), from the logic's render on every frame()
    // (fury_logic.h fury_glow_color, fury_wave_pivot). Draw 3 is recorded
    // once per byte n = 0..kGlowChoices-1, constants (n, n, n, 0) / 255
    // (Player::blend_choices), so a frame only picks one; draw 4's 16
    // vertices are rewritten. Before any frame(): the record's.
    static constexpr uint32_t kGlowChoices = 39;
    uint32_t glow_byte() const { return reader_ ? reader_->blend_choice() : 0; }
    uint32_t recorded_glow_byte() const { return rec_glow_; }
    const float* wave_pivot() const { return pivot_; }             // as drawn
    const float (*recorded_wave() const)[8] { return rec_wave_; }  // draw 4 as recorded
    // Frames whose colour was no choice, or whose pivot the logic could not
    // give (w == 0, no cloud boxes): the last frame's kept.
    int glow_kept() const { return glow_kept_; }
    int pivot_kept() const { return pivot_kept_; }

private:
    FuryBackdrop logic_;
    FuryEffects eff_;
    bool keep_history_ = false, history_skipped_ = false, merge_strips_ = true;
    std::string history_note_;
    Player::Patch* trail_ = nullptr;     // draw 2 (per frame: its fc2 is the trail toggle's)
    float rec_trail_[4]{};               // draw 2's fc2 as recorded (Feedback 0.647)
    float rec_fc3_ = 0, held_fc3_ = 0, rec_gate_y_ = 0;   // draw 25 fc3, the held fc3, draw 22's gate, recorded
    bool expo_off_ = false;              // the exposure toggle off: held, adapted unseen
    bool fx_ = false, show_fx_ = true;
    int height_ = 720;
    // The opcodes' cellGcmSetViewport space, as the runner passes it
    // (0x46594): the composite in pixels, the display size (prepare: draw
    // 25's target; 720p 1280x720 on the 2560x720 grid at 2x1 samples).
    int fx_w_ = 1280, fx_h_ = 720;
    float exposure_ = 0, luma_ = 0, adapted0_ = 0, hold_fc3_ = 0;
    bool hold_exposure_ = false;
    FuryExposure expo_;
    Player* reader_ = nullptr;            // prepare's player: the exposure's read, the glow's choice
    int read_cols_ = 0, read_rows_ = 0;
    uint32_t extra_ = 0;   // the record's sub-effect draws: chain + alternatives
    uint32_t fx_mask_ = 0, bd_mask_ = 0, st_mask_ = 0, main_bit_ = 0;
    int fx_drawn_ = 0;
    bool fx_missing_ = false;
    // A chain and its alternatives (the backdrop's after draw 5, the start
    // effect's after draw 25): their first draws and segment bits.
    struct Alt { uint32_t draw = 0, bit = 0; };
    struct Alts {
        uint32_t chain_bit = 0;
        Alt strips, blend, level[6];
        Player::Patch* blend_p = nullptr;
        Player::Patch* level_p[6]{};
        Player::Patch* strips_p[kFxStrips]{};
    };
    Alts bd_, st_;
    // Classifies draws first..end-1 as alternatives (strips, blend, level
    // 1..4) of a chain whose level 0 is cw x ch; adds their segments and
    // per-frame draws.
    bool parse_alts(Player& player, uint32_t first, uint32_t end, uint32_t cw, uint32_t ch, Alts& a,
                    std::vector<Player::Segment>& segments, std::vector<uint32_t>& per_frame, std::string& err);
    bool patch_alts(Player& player, Alts& a, std::string& err);
    // One opcode's draws written into a's alternatives: the segment bits to
    // draw (0: none), what was drawn and whether it had no alternative, and
    // the viewport transform the step leaves (for the band; `band` is left
    // as given when the step sets none).
    uint32_t fill_alts(Alts& a, int op, int32_t seed, float band[2][4], int& drawn, bool& missing);
    Player::Patch *particles_ = nullptr, *band_ = nullptr, *gate_ = nullptr, *resolve_ = nullptr;
    Player::Patch* wave_ = nullptr;
    uint32_t rec_glow_ = 0;
    float rec_wave_[16][8]{}, pivot_[2]{};
    int glow_kept_ = 0, pivot_kept_ = 0;
    void update_post();
    // OnEnable's start effect (prepare: the record has its chain and
    // alternatives after draw 25): its draws, whether frame() draws it, what
    // it drew.
    uint32_t start_extra_ = 0;
    bool draw_start_ = false;
    int st_drawn_ = 0;
    bool st_missing_ = false;
    void set_start(int op, int32_t seed);
    double band_t0_ = 0;                  // the timer time whose band (fury_band) is the record's
    bool band_exact_ = false;             // the record's 8 band vertices are fury_band(band_t0_)'s
    float band_tail_[2][4]{};             // the band's viewport transform (c[512..513]), as recorded
    FuryStrip fx_buf_[kFxStrips];
    std::unique_ptr<FuryClouds> clouds_;   // load_clouds until prepare
    Player* player_ = nullptr;             // with clouds
    int cloud_a_ = -1, cloud_b_ = -1, rec_a_ = -1, rec_b_ = -1;
    bool follow_clouds_ = true;            // the logic's clouds (until set_clouds)
    std::vector<FuryCloudBox> boxes_;      // the clouds' boxes, for the logic (load_clouds, load_models)
    std::vector<std::string> names_;
    bool have_boxes_ = false;
    int models_ = 0;                       // load_models: the set's size (the logic's table)
    bool instance_clouds(Player& player, const std::string& what, std::string& err);
    int kind_ = 3;
    bool check_kind_ = true;
    // Variants of draw 1 (Player::variants; one, draw 1, without clouds):
    // their constants and modes, and the variant of each mode (-1: none).
    static constexpr int kMaxVariants = 16;
    Player::Patch* var_patch_[kMaxVariants]{};
    int var_mode_[kMaxVariants]{};
    int nvar_ = 0;
    int mode_var_[12] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
    Player::Patch* cur_particles_ = nullptr;   // the variant drawn: where the constants go
    bool update_particles();

    uint32_t at(uint32_t draw) const { return fx_ && draw >= kFxFirst ? draw + extra_ : draw; }
    void set_fx(int op, int32_t seed);
    void frame_dt(double seconds, bool has_dt, float dt);
};
