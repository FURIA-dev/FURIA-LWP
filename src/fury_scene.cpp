#include "fury_scene.h"

#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ---- the effect toggles (fury_scene.h FuryEffects) --------------------------
const char* const FuryEffects::kKeys[] = { "music", "particle_pulse", "glow_pulse", "wave", "start_pulse", "colour_ramp",
                                           "fog", "dof", "camera_motion", "paths_static", "paths_morph", "paths_dynamic", "trail", "glow",
                                           "band", "scanlines", "bloom", "exposure", "start_effect", "glitch", nullptr };

static bool* effect_field(FuryEffects& e, const std::string& n)
{
    bool* f[] = { &e.music, &e.particle_pulse, &e.glow_pulse, &e.wave, &e.start_pulse, &e.colour_ramp, &e.fog, &e.dof,
                  &e.camera_motion,
                  &e.paths_static, &e.paths_morph, &e.paths_dynamic, &e.trail, &e.glow, &e.band, &e.scanlines, &e.bloom,
                  &e.exposure, &e.start_effect, &e.glitch };
    for (int i = 0; FuryEffects::kKeys[i]; i++)
        if (n == FuryEffects::kKeys[i]) return f[i];
    return nullptr;
}

bool FuryEffects::set(const std::string& name, bool on)
{
    bool* f = effect_field(*this, name);
    if (f) *f = on;
    return f != nullptr;
}

bool FuryEffects::get(const std::string& name) const
{
    bool* f = effect_field(const_cast<FuryEffects&>(*this), name);
    return f ? *f : false;
}

// GetPrivateProfileInt's reading, for the keys here: [section] lines, key=value
// with spaces around either trimmed, ';' comments, an integer value (non-zero
// on); the first occurrence of a key in its section wins.
bool FuryEffects::load_ini(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string sec;
    bool seen[32] = {};
    char line[512];
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    while (fgets(line, sizeof line, f)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == ';') continue;
        if (s[0] == '[') { sec = trim(s.substr(1, s.find(']') == std::string::npos ? std::string::npos : s.find(']') - 1)); continue; }
        const size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(s.substr(0, eq));
        for (char& c : key) c = (char)tolower((unsigned char)c);
        for (char& c : sec) c = (char)tolower((unsigned char)c);
        if (sec == "colours") {
            for (int i = 0; FuryColours::kIniKeys[i]; i++)
                if (key == FuryColours::kIniKeys[i] && !seen[24 + i]) { seen[24 + i] = true; colours.set_ini(key, trim(s.substr(eq + 1))); }
            continue;
        }
        const bool here = (sec == "effects" && key != "glitch") || (sec == "display" && key == "glitch");
        if (!here) continue;
        for (int i = 0; kKeys[i]; i++)
            if (key == kKeys[i] && !seen[i]) { seen[i] = true; set(key, atoi(trim(s.substr(eq + 1)).c_str()) != 0); }
    }
    fclose(f);
    return true;
}

void FuryScene::set_effects(const FuryEffects& e)
{
    eff_ = e;
    logic_.set_toggles(e.logic());
    show_fx_ = e.glitch;
    draw_start_ = e.start_effect;
}

void FuryScene::update_effects(const FuryEffects& e)
{
    FuryEffects n = e;
    n.glow = eff_.glow; n.band = eff_.band; n.scanlines = eff_.scanlines; n.bloom = eff_.bloom;   // prepare's
    eff_ = n;
    logic_.set_toggles(n.logic());
    if (trail_) for (int k = 0; k < 4; k++) trail_->ps[2][k] = n.trail ? rec_trail_[k] : 0.0f;
    expo_off_ = !n.exposure;
}

void FuryScene::adopt(const FuryScene& old)
{
    logic_ = old.logic_;
    logic_.set_clouds(have_boxes_ ? boxes_.data() : nullptr, (int)boxes_.size());   // this scene's copy of the boxes
    logic_.set_toggles(eff_.logic());
    // A model set (load_models): the old logic's clouds by name in this set.
    // The same set gives the same indices, which retable keeps as they are.
    const bool same_set = names_ == old.names_;
    if (models_ > 0) {
        auto find = [&](int i) { return i >= 0 && i < (int)old.names_.size() ? cloud_index(old.names_[i].c_str()) : -1; };
        logic_.retable(models_, find(old.logic_.cloud()), find(old.logic_.next_cloud()));
    }
    expo_ = old.expo_;
    exposure_ = old.exposure_; luma_ = old.luma_;
    show_fx_ = old.show_fx_; draw_start_ = old.draw_start_;
    glow_kept_ = old.glow_kept_; pivot_kept_ = old.pivot_kept_;
    memcpy(pivot_, old.pivot_, sizeof pivot_);
    if (wave_ && old.wave_) memcpy(wave_->verts, old.wave_->verts, (size_t)wave_->nverts * wave_->stride);
    if (reader_ && old.reader_) reader_->select_blend(old.reader_->blend_choice());
    if (!old.follow_clouds_) {
        if (same_set) set_clouds(old.cloud_a_, old.cloud_b_);
        else {
            const int a = cloud_index(old.cloud_name(old.cloud_a_)), b = cloud_index(old.cloud_name(old.cloud_b_));
            if (a >= 0 && b >= 0) set_clouds(a, b);
        }
    }
}

int FuryScene::cloud_index(const char* s) const
{
    for (size_t i = 0; i < names_.size(); i++) if (names_[i] == s) return (int)i;
    char* end = nullptr;
    const long v = strtol(s, &end, 10);
    return end != s && !*end && v >= 0 && v < (long)names_.size() ? (int)v : -1;
}

// The loaded clouds (clouds_) as draw 1's instance sources, the boxes to the
// logic, the first selection: the record's own pair if it is among them.
bool FuryScene::instance_clouds(Player& player, const std::string& what, std::string& err)
{
    const size_t n = clouds_->points.size();
    std::vector<Player::InstanceSource> src(n);
    for (size_t i = 0; i < n; i++) src[i] = { clouds_->points[i].data(), (uint32_t)clouds_->points[i].size() };
    // Draw 1 lies before the sub-effect draws (at(1) == 1 in either layout).
    if (!player.instance(1, src, 0, 0, err)) { clouds_.reset(); return false; }
    player.recorded_sources(rec_a_, rec_b_);
    if (rec_a_ < 0 && !models_) { err = "draw 1's vertices are no cloud's (" + what + ")"; clouds_.reset(); return false; }
    // The boxes (the .points2 headers) for the morph and dynamic modes' constants.
    boxes_ = clouds_->boxes;
    names_ = clouds_->names;
    have_boxes_ = true;
    logic_.set_clouds(boxes_.data(), (int)boxes_.size());
    if (rec_a_ < 0) { cloud_a_ = cloud_b_ = 0; }
    else { cloud_a_ = rec_a_; cloud_b_ = rec_b_ >= 0 ? rec_b_ : rec_a_; }
    player.select_sources((uint32_t)cloud_a_, (uint32_t)cloud_b_);   // before prepare: the first selection
    // A static record has no attribute 5: B only bounds the count, and B = A
    // keeps the recorded count (min(A, B) = A).
    player_ = &player;
    return true;
}

bool FuryScene::load_clouds(Player& player, const std::string& dir, std::string& err)
{
    clouds_.reset(new FuryClouds);
    if (!clouds_->load(dir, err)) { clouds_.reset(); return false; }
    models_ = 0;
    logic_.set_models(0);
    return instance_clouds(player, dir, err);
}

bool FuryScene::load_models(Player& player, const std::vector<std::wstring>& files, const std::vector<std::string>& names,
                            std::string& skipped, std::string& err)
{
    clouds_.reset(new FuryClouds);
    if (!clouds_->load_files(files, names, skipped, err)) { clouds_.reset(); return false; }
    models_ = (int)clouds_->points.size();
    logic_.set_models(models_);
    const bool ok = instance_clouds(player, "the model set", err);
    if (fury_time_on()) fury_time_stage("scene: clouds given to draw 1 (the record's pair found)");
    return ok;
}

void FuryScene::set_clouds(int a, int b)
{
    const int n = (int)names_.size();
    if (!player_ || a < 0 || a >= n || b < 0 || b >= n) return;
    follow_clouds_ = false;
    cloud_a_ = a; cloud_b_ = b;
    player_->select_sources((uint32_t)a, (uint32_t)b);
}

// c[462] of each mode's block as particle_constants (fury_logic.cpp) writes
// it, the same on every frame: 2 the depthFade factors 1/(3-1), 1/(1-3); 9,
// 10, 11, 5 their animationFactors.
bool FuryScene::mode_tag(int mode, float out[4])
{
    static const struct { int mode; float v[4]; } kTags[] = {
        { 2, { 0.5f, -0.5f, 0.0f, 0.0f } }, { 9, { 1.0f, 20.0f, 10.0f, 0.0f } }, { 10, { 1.5f, 10.0f, 10.0f, 0.0f } },
        { 11, { 2.0f, 12.0f, 2.0f, 0.0f } }, { 5, { 5.0f, 10.0f, 20.0f, 0.0f } } };
    for (const auto& t : kTags)
        if (t.mode == mode) { memcpy(out, t.v, sizeof t.v); return true; }
    return false;
}

// The modes PickPath can give a path of forced kind `forced` (force_kind's
// numbering) with these paths: their effect modes as the clip keeps them (0,
// 2, 5, 9, 10, 11, else 2); mode 2 too where a path of the kind is too short
// (duration <= 1e-4), since PickPath can then end on static path 0.
static void reachable_modes(const FuryEnv& env, int forced, bool out[12])
{
    for (int m = 0; m < 12; m++) out[m] = false;
    auto keep = [](int m) { return m == 0 || m == 2 || m == 5 || m == 9 || m == 10 || m == 11 ? m : 2; };
    const float lo = 1e-4f;   // 0x38d1b717
    const bool any = forced <= 0, morph = any || forced == 1, dyn = any || forced == 2;
    const bool stat = any || (forced != 1 && forced != 2);
    if (stat) out[2] = true;
    for (int i = 0; i < 8 && morph; i++) {
        if (env.morph[i].duration > lo) out[keep(env.morph[i].effect_mode)] = true;
        else out[2] = true;
    }
    for (int i = 0; i < 4 && dyn; i++) {
        const FuryPath* s = env.dyn[i].sec;
        const float d = ((s[0].duration + s[1].duration) + s[2].duration) + s[3].duration;
        if (d > lo) out[keep(env.dyn[i].effect_mode)] = true;
        else out[2] = true;
    }
}

bool FuryScene::can_play(const FuryEnv& env, int forced, std::string* missing) const
{
    bool need[12];
    reachable_modes(env, forced, need);
    std::string list;
    for (int m = 0; m < 12; m++)
        if (need[m] && mode_var_[m] < 0) list += (list.empty() ? "" : ", ") + std::to_string(m);
    if (missing) *missing = list;
    return list.empty();
}

bool FuryScene::prepare(Player& player, bool fx, std::string& err)
{
    struct Free { std::unique_ptr<FuryClouds>& c; ~Free() { c.reset(); } } free_clouds{ clouds_ };   // copied by Player::prepare
    fx_ = fx;
    std::vector<uint32_t> per_frame;
    std::vector<Player::Segment> segments;
    // The display height the frame was recorded at: the final composite's
    // (draw 25 of either layout) target, 1280x720 or 1920x1080. The logic's
    // levels take it (FuryBackdrop::start).
    {
        const uint32_t n = player.draws();
        if (n < kBaseDraws) { err = "the recording has " + std::to_string(n) + " draws, not the menu frame's 51"; return false; }
        const Player::DrawInfo out = player.draw_info(n - (kBaseDraws - kDraws));
        if (!((out.target_w == 1280 && out.target_h == 720) || (out.target_w == 1920 && out.target_h == 1080))) {
            err = "the background's last draw writes " + std::to_string(out.target_w) + "x" + std::to_string(out.target_h) +
                  ", not 1280x720 or 1920x1080";
            return false;
        }
        height_ = (int)out.target_h;
        // The opcodes' cellGcmSetViewport space: the composite in pixels, the
        // display size (720p: 1280x720 on its 2560x720 grid at 2x1 samples;
        // 1080p: 1920x1080). The chain's level 0 is half of it (640x360,
        // 960x540), each next level half again, rounded down (.. 40x22, 60x33).
        fx_w_ = (int)out.target_w; fx_h_ = (int)out.target_h;
    }
    const uint32_t cw = (uint32_t)fx_w_ / 2, ch = (uint32_t)fx_h_ / 2;   // chain level 0
    auto chain_ok = [&](uint32_t first) {
        for (uint32_t k = 0; k < kFxChain; k++) {
            const Player::DrawInfo i = player.draw_info(first + k);
            if (i.target_w != cw >> k || i.target_h != ch >> k) {
                err = "draw " + std::to_string(first + k) + " is not a chain's level " + std::to_string(k);
                return false;
            }
        }
        return true;
    };
    bd_ = Alts{}; st_ = Alts{};
    start_extra_ = 0; main_bit_ = 0;
    if (fx) {
        // The layout (fury_scene.h), read from the record. The frame's own
        // draw 6, the band (8 vertices of 48 bytes), ends the backdrop's
        // alternatives; draws past the 51 and those are the start effect's.
        const uint32_t n = player.draws();
        if (n <= kBaseDraws + kFxChain) { err = "the recording has no sub-effect draws after draw 5 (tools/rec_splice.py alts)"; return false; }
        uint32_t band = 0;
        for (uint32_t d = kFxFirst + kFxChain; d <= n && !band; d++) {
            const Player::DrawInfo i = player.draw_info(d);
            if (i.nverts == 8 && i.stride == 48) band = d;
        }
        if (!band || band - kFxFirst + kBaseDraws > n) { err = "no band draw after the sub-effect draws"; return false; }
        extra_ = band - kFxFirst;
        start_extra_ = n - kBaseDraws - extra_;
        if (!chain_ok(kFxFirst)) return false;
        bd_.chain_bit = 1u << segments.size();
        segments.push_back({ kFxFirst, kFxFirst + kFxChain - 1 });
        if (!parse_alts(player, kFxFirst + kFxChain, kFxFirst + extra_, cw, ch, bd_, segments, per_frame, err)) return false;
        if (start_extra_) {
            // OnEnable's start effect after draw 25: its chain copies draw 25's
            // output (the display buffer), its opcode draws into it.
            const uint32_t s0 = at(kDraws) + 1;
            if (start_extra_ <= kFxChain || !chain_ok(s0) || player.draw_info(s0).tex != player.bound(at(kDraws), -1)) {
                err = "the draws after draw 25 are not a chain from its output (the start effect's layout)";
                return false;
            }
            main_bit_ = 1u << segments.size();
            segments.push_back({ kFxFirst + extra_, at(kDraws) });
            st_.chain_bit = 1u << segments.size();
            segments.push_back({ s0, s0 + kFxChain - 1 });
            if (!parse_alts(player, s0 + kFxChain, s0 + start_extra_, cw, ch, st_, segments, per_frame, err)) return false;
            for (uint32_t d = s0 + kFxChain; d < s0 + start_extra_; d++)
                if (player.bound(d, -1) != player.bound(at(kDraws), -1)) {
                    err = "start effect draw " + std::to_string(d) + " does not draw into draw 25's output";
                    return false;
                }
        }
    }
    for (uint32_t d : { at(1), at(4), at(6), at(22), at(25) }) per_frame.push_back(d);
    per_frame.push_back(at(2));   // its fc2: the trail toggle's (start, update_effects)
    // The glow (draw 3): its blend constants (n, n, n, 0) / 255 as the engine
    // converts the game's colour (rsx_draw_engine.c), n = 0..38: what
    // fury_glow_color can give (5..38; 0 for a NaN), one command buffer each.
    // With the glow off, draws 3 and 4 are not drawn: no choices.
    if (eff_.glow) {
        std::vector<Player::Blend> k(kGlowChoices);
        for (uint32_t n = 0; n < kGlowChoices; n++) {
            const float v = (float)n / 255.0f;
            k[n] = { { v, v, v, 0.0f } };
        }
        player.blend_choices(at(3), k);
    }
    // The exposure's read (fury_logic.h, FuryExposure): the last ladder
    // pass's target (draw 21: 0x01680000 160x90 at 720p, 0x01790000 240x135
    // at 1080p), the rectangle the game reads, copied at every frame's end.
    std::vector<Player::Read> reads;
    {
        const uint32_t t = player.bound(at(21), -1);
        const Player::DrawInfo i = player.draw_info(at(21));
        const uint32_t want_w = height_ == 720 ? 160 : 240, want_h = height_ == 720 ? 90 : 135;
        if (!t || i.target_w != want_w || i.target_h != want_h) {
            err = "draw 21 does not write the " + std::to_string(want_w) + "x" + std::to_string(want_h) +
                  " luminance target (the menu frame's layout)";
            return false;
        }
        int x, y, c, r;
        fury_exposure_rect((int)i.target_w, (int)i.target_h, x, y, c, r);
        read_cols_ = c; read_rows_ = r;
        // Read whatever the exposure toggle says: off, the adaptation runs
        // on unseen (update_effects).
        reads.push_back({ t, (uint32_t)x, (uint32_t)y, (uint32_t)c, (uint32_t)r });
    }
    // The ping-pong pairs, as the recording binds them:
    //   the glow pair: draw 4 waves draw 3's target into its own, which draw 3
    //     adds onto next frame (pin/static: target16 -> target12; pin1080:
    //     the same draws at 960x540);
    //   the bloom history: the one draw of the ladder that blends a texture
    //     the frame does not draw, the previous frame's copy of its own target
    //     (pin/static draw 12: target39 -> tex44 through its sRGB view, 320x180;
    //     pin1080/static draw 11: target35 -> tex40, 480x270; the 1080p ladder
    //     has one 1920 -> 960 copy fewer and one blur pass more).
    const uint32_t glow_from = player.bound(at(4), -1), glow_to = player.bound(at(3), -1);
    if (!glow_from || !glow_to || player.draw_info(at(4)).tex != glow_to) {
        err = "draws 3 and 4 are not the glow pair (the menu frame's layout)";
        return false;
    }
    uint32_t bloom = 0;
    {
        std::vector<uint32_t> drawn;
        for (uint32_t d = 1; d <= kDraws; d++) drawn.push_back(player.bound(at(d), -1));
        for (uint32_t d = kFxFirst; d <= kDraws; d++) {
            const Player::DrawInfo i = player.draw_info(at(d));
            if (!i.blend || !i.tex || i.tex_w != i.target_w || i.tex_h != i.target_h || i.tex_mips != 1) continue;
            bool is_target = false;
            for (uint32_t t : drawn) is_target |= t == i.tex;
            if (is_target) continue;
            if (bloom) { err = "two draws blend an undrawn texture (draws " + std::to_string(bloom) + ", " + std::to_string(d) + ")"; return false; }
            bloom = d;
        }
    }
    if (!bloom || !player.bound(at(bloom), 0)) { err = "no bloom-history draw (the menu frame's layout)"; return false; }
    // The bloom history is Photo Mode's motion blur (renderer.md): draw 25
    // lerps the frame towards it by its alpha times fc0.x, which only Photo
    // Mode sets (0 at the menu, in every record). Unless keep_history, it is
    // not drawn and not carried, whatever the toggles, when the record shows
    // it dead: the history is the two draws (`bloom` - 1, `bloom`) into one
    // target, draw 25's fc0.x is 0, and no draw but those two and draw 25
    // samples that target or its carry (the last frame's copy, which `bloom`
    // blends). Its target then stays as created (cleared): a finite 0 times
    // fc0.x = 0 leaves draw 25's RGB and alpha unchanged.
    const uint32_t hist = player.bound(at(bloom), -1), hist_prev = player.bound(at(bloom), 0);
    {
        std::string why;
        float fc0[4] = {};
        if (player.bound(at(bloom - 1), -1) != hist) {
            why = "the bloom history is not two draws into one target";
        } else if (!player.recorded_ps(at(kDraws), 0, fc0)) {
            why = "draw 25 has no fc0";
        } else if (fc0[0] != 0.0f) {
            char b[96]; snprintf(b, sizeof b, "draw 25's fc0.x is %.9g, not 0", fc0[0]);
            why = b;
        } else {
            for (uint32_t obj : { hist, hist_prev })
                for (uint32_t d : player.samplers_of(obj, at(kDraws) + start_extra_))
                    if (d != at(bloom - 1) && d != at(bloom) && d != at(kDraws) && why.empty())
                        why = "draw " + std::to_string(d) + " samples the bloom history";
        }
        history_skipped_ = !keep_history_ && why.empty();
        history_note_ = "the bloom history (draws " + std::to_string(at(bloom - 1)) + ", " + std::to_string(at(bloom)) + ") " +
                        (history_skipped_ ? std::string("not drawn: draw 25 weighs it by fc0.x = 0")
                         : keep_history_ ? std::string("drawn (keep_history)")
                         : "drawn: " + why);
    }
    // The effect toggles' skipped draws (FuryEffects) and the carries they
    // leave without a use:
    //   glow off:      draws 3, 4 (the glow pair's two passes) and the pair's
    //                  carry; both stay black (created cleared), so draw 5
    //                  adds nothing of them
    //   band off:      draw 6 (and its snapshot of the composite, which only
    //                  it reads: Player::skip_draws)
    //   scanlines off: draw 7
    //   bloom off:     the bloom history (the draw before `bloom`, writing its
    //                  target, and `bloom`; 720p 11, 12, 1080p 10, 11: read
    //                  by draw 25 only through its fc0.x = 0, so dead in every
    //                  record), the gate and the two blurs (22-24), the
    //                  history's carry; draw 25's bloom weight fc2.x is 0
    //                  (start()). The exposure's ladder (before 22) is drawn.
    std::vector<uint32_t> skip;
    if (!eff_.glow) { skip.push_back(at(3)); skip.push_back(at(4)); }
    if (!eff_.band) skip.push_back(at(6));
    if (!eff_.scanlines) skip.push_back(at(7));
    if (!eff_.bloom) {
        if (player.bound(at(bloom - 1), -1) != player.bound(at(bloom), -1)) {
            err = "the bloom history is not two draws into one target (the menu frame's layout)";
            return false;
        }
        for (uint32_t d : { bloom - 1, bloom, 22u, 23u, 24u }) skip.push_back(at(d));
    } else if (history_skipped_) {
        skip.push_back(at(bloom - 1)); skip.push_back(at(bloom));
    }
    player.skip_draws(skip);
    std::vector<Player::Carry> carry;
    if (eff_.glow) carry.push_back({ glow_from, glow_to });
    if (eff_.bloom && !history_skipped_) carry.push_back({ hist, hist_prev });
    // The strip runs (the backdrop's and the start effect's alternatives, found
    // by shape in parse_alts): each one render pass where Player's rule holds
    // (Player::merge_runs, checked draw by draw as the frame is built).
    std::vector<Player::Segment> runs;
    if (merge_strips_)
        for (const Alts* a : { &bd_, &st_ })
            if (a->strips.draw) runs.push_back({ a->strips.draw, a->strips.draw + kFxStrips - 1 });
    player.merge_runs(runs);
    // The per-frame draws whose vertices and vertex constants this scene never
    // writes (their fragment constants only: the trail's fc2, the gate's, the
    // resolve's): Player::dont_care_loads may prove them from the recording, and
    // their patches then carry no vs or verts.
    player.fixed_geometry({ at(2), at(22), at(25) });
    if (fury_time_on()) fury_time_stage("scene: prepare: the layout read");
    if (!player.prepare(at(kDraws) + start_extra_, err, per_frame, carry, segments, reads)) return false;
    bd_mask_ = st_mask_ = 0;
    fx_mask_ = main_bit_;   // the frame's own draws, before any step
    reader_ = &player;
    rec_glow_ = player.blend_choice();

    // Draw 1's programs: the draw and its variants (instanced), or the draw
    // alone; each one's mode from its recorded c[462] (mode_tag).
    for (int& v : mode_var_) v = -1;
    const uint32_t nv = player_ ? player.variants() : 1;
    if (nv < 1 || nv > (uint32_t)kMaxVariants) { err = "draw 1 has " + std::to_string(nv) + " variants"; return false; }
    nvar_ = (int)nv;
    for (int k = 0; k < nvar_; k++) {
        Player::Patch* p = player_ ? player.variant_patch((uint32_t)k) : player.patch(at(1));
        if (!p) { err = "draw 1's constants"; return false; }
        int mode = -1;
        for (int m : { 2, 9, 10, 11, 5 }) {
            float t[4];
            if (mode_tag(m, t) && !memcmp(p->vs[462], t, sizeof t)) mode = m;
        }
        if (mode < 0 || (player_ && player.variant_has_b((uint32_t)k) != (mode != 2))) {
            err = "draw 1, variant " + std::to_string(k) + ": no known mode's program (c[462] and attribute 5)";
            return false;
        }
        var_patch_[k] = p; var_mode_[k] = mode;
        mode_var_[mode] = k;   // the last of a mode: a variant before the draw's own program

    }
    cur_particles_ = var_patch_[0];
    if (fury_time_on()) fury_time_stage("scene: prepared (draw 1's variants)");
    return true;
}

bool FuryScene::parse_alts(Player& player, uint32_t first, uint32_t end, uint32_t cw, uint32_t ch, Alts& a,
                           std::vector<Player::Segment>& segments, std::vector<uint32_t>& per_frame, std::string& err)
{
    for (uint32_t d = first; d < end;) {
        const Player::DrawInfo i = player.draw_info(d);
        const uint32_t bit = 1u << segments.size();
        int level = 0;
        for (int L = 1; L <= 4; L++) if (i.tex_w == cw >> L && i.tex_h == ch >> L && i.tex_mips == 1) level = L;
        if (i.nverts == 4 && i.stride == 32 && i.tex_w == cw && i.tex_h == ch && i.tex_mips == 5 && !a.strips.draw) {
            uint32_t k = d;
            while (k < end && k - d < kFxStrips + 1) {
                const Player::DrawInfo s = player.draw_info(k);
                if (s.nverts != 4 || s.stride != 32 || s.tex_mips != 5) break;
                k++;
            }
            if (k - d != kFxStrips) { err = "strips at draw " + std::to_string(d) + ": " + std::to_string(k - d) + ", not 501"; return false; }
            a.strips = { d, bit };
            segments.push_back({ d, k - 1 });
            for (uint32_t s = d; s < k; s++) per_frame.push_back(s);
            d = k;
            continue;
        }
        if (i.nverts == 4 && i.blend && !i.tex && !a.blend.draw) a.blend = { d, bit };
        else if (i.nverts == 4 && !i.blend && level && !a.level[level].draw) a.level[level] = { d, bit };
        else { err = "draw " + std::to_string(d) + " is no sub-effect alternative (or a second of its kind)"; return false; }
        segments.push_back({ d, d });
        per_frame.push_back(d);
        d++;
    }
    return true;
}

bool FuryScene::patch_alts(Player& player, Alts& a, std::string& err)
{
    if (a.strips.draw) {
        for (uint32_t i = 0; i < kFxStrips; i++) {
            a.strips_p[i] = player.patch(a.strips.draw + i);
            // fill_alts's unused strips rely on the program's w = c[467].y = 1
            // (the strip program's own constant, pin/morph11).
            Player::Patch* p = a.strips_p[i];
            if (!p || p->nverts != 4 || p->stride != 32 || p->vs[467][1] != 1.0f) {
                err = "the strips at draw " + std::to_string(a.strips.draw) + " are not pin/morph11's";
                return false;
            }
        }
    }
    if (a.blend.draw && !(a.blend_p = player.patch(a.blend.draw))) { err = "blend patch"; return false; }
    for (int L = 1; L <= 4; L++)
        if (a.level[L].draw && !(a.level_p[L] = player.patch(a.level[L].draw))) { err = "level patch"; return false; }
    return true;
}

bool FuryScene::update_particles()
{
    const int m = logic_.mode(), k = m >= 0 && m < 12 ? mode_var_[m] : -1;
    if (k < 0) return false;
    if (player_) {
        if (follow_clouds_) { cloud_a_ = logic_.cloud(); cloud_b_ = logic_.next_cloud(); }
        player_->select_instanced((uint32_t)k, (uint32_t)cloud_a_, (uint32_t)cloud_b_);
    }
    cur_particles_ = var_patch_[k];
    logic_.particle_constants(cur_particles_->vs);
    return true;
}

// The glow and the wave from the logic's render (fury_logic.h): draw 3's
// command buffer of the blend colour's byte, draw 4's vertices around the
// pivot. A colour that is no choice (none is expected) or a pivot the logic
// cannot give (w == 0; no cloud boxes) keeps what the last frame drew.
void FuryScene::update_post()
{
    const uint32_t c = logic_.glow_color(), n = c & 0xFFu;
    if (reader_ && c == (n << 16 | n << 8 | n) && n < kGlowChoices) reader_->select_blend(n);
    else glow_kept_++;
    float p[2];
    if (!wave_) return;   // the glow off: draw 4 not drawn
    if (logic_.wave_pivot(p)) {
        float v[16][8];
        fury_wave_vertices(p, v);
        memcpy(wave_->verts, v, sizeof v);
        memcpy(pivot_, p, sizeof pivot_);
    } else {
        pivot_kept_++;
    }
}

bool FuryScene::force_path(int kind, int path, int frame, int a, int b)
{
    logic_.jump(kind, path, frame, a, b);
    return update_particles();
}

bool FuryScene::start(Player& player, const FuryEnv& env, uint32_t seed, std::string& err)
{
    particles_ = player.patch(at(1)); band_ = player.patch(at(6)); gate_ = player.patch(at(22));
    resolve_ = player.patch(at(25)); wave_ = player.patch(at(4));
    trail_ = player.patch(at(2));
    // Draws an effect toggle skips (prepare) have no patch: band (6), glow
    // (4), bloom (22); their values are then neither checked nor written.
    if (!particles_ || (eff_.band && !band_) || (eff_.bloom && !gate_) || !resolve_ || (eff_.glow && !wave_) ||
        !trail_ || (band_ && (band_->nverts != 8 || band_->stride != 48))) {
        err = "the recording is not the pinned static frame (draws 1, 4, 6, 22, 25)";
        return false;
    }
    // Draw 4 holds the wave's 16 vertices as fury_wave_vertices builds them
    // from its pivot (vertex 1's position): rebuilt from it, byte for byte.
    if (wave_ && (wave_->nverts != 16 || wave_->stride != 32)) { err = "draw 4 is not the wave (16 vertices of 32 bytes)"; return false; }
    if (wave_) memcpy(rec_wave_, wave_->verts, sizeof rec_wave_);
    if (wave_) {
        const float pivot[2] = { rec_wave_[1][0], rec_wave_[1][1] };
        float v[16][8];
        fury_wave_vertices(pivot, v);
        if (memcmp(v, rec_wave_, sizeof v)) { err = "draw 4's vertices are not the wave's around their pivot (fury_wave_vertices)"; return false; }
        memcpy(pivot_, pivot, sizeof pivot_);
    }
    if (rec_glow_ >= kGlowChoices) { err = "draw 3's blend constants are no glow choice"; return false; }
    // Draw 22 (the bloom gate) holds the gate in c[2..5].y, as recorded:
    // (0.75, y, 2, 0) four times.
    for (int c = 3; gate_ && c <= 5; c++)
        if (memcmp(gate_->ps[c], gate_->ps[2], sizeof gate_->ps[2]) || gate_->ps[2][0] != 0.75f || gate_->ps[2][2] != 2.0f) {
            err = "draw 22's constants are not the bloom gate's (c[2..5] = 0.75, y, 2, 0)";
            return false;
        }
    // The band (fury_band, func_00044BD0): the timer time T0 whose band is the
    // record's, searched from the recorded top edge (vertex 0's y); the
    // record's 8 positions' y and texture v must then be fury_band(T0)'s,
    // bit for bit, in the game's vertex order (top, middle, middle, top,
    // bottom, middle, middle, bottom).
    band_exact_ = false;
    if (band_) {
        const float top = ((float*)band_->verts)[1];
        const double base = (double)(1.0f - top) / (double)0.6f;
        band_t0_ = base;
        bool found = false;
        for (int k = 0; k <= 4096 && !found; k++)
            for (int sgn = -1; sgn <= 1 && !found; sgn += 2) {
                double t = base;
                for (int i = 0; i < k; i++) t = std::nextafter(t, sgn * 1e300);
                float y[3], v[3];
                fury_band(t, y, v);
                if (y[0] == top) { band_t0_ = t; found = true; }
            }
        float y[3], v[3];
        fury_band(band_t0_, y, v);
        static const int row[8] = { 0, 1, 1, 0, 2, 1, 1, 2 };
        band_exact_ = found;
        for (uint32_t i = 0; i < 8; i++) {
            const float* p = (const float*)(band_->verts + i * 48);
            band_exact_ = band_exact_ && p[1] == y[row[i]] && p[5] == v[row[i]];
        }
    }
    if (band_) memcpy(band_tail_, band_->vs[512], sizeof band_tail_);
    if (!patch_alts(player, bd_, err) || !patch_alts(player, st_, err)) return false;
    // The toggles' constants: the trail's feedback weight (draw 2 fc2,
    // Feedback 0.647; update_effects) and draw 25's bloom weight (fc2.x) 0;
    // the exposure held (expo_off_; frame_dt).
    memcpy(rec_trail_, trail_->ps[2], sizeof rec_trail_);
    if (!eff_.trail) for (int k = 0; k < 4; k++) trail_->ps[2][k] = 0.0f;
    if (!eff_.bloom) resolve_->ps[2][0] = 0.0f;
    expo_off_ = !eff_.exposure;
    rec_fc3_ = resolve_->ps[3][0];
    rec_gate_y_ = gate_ ? gate_->ps[2][1] : 0.0f;
    held_fc3_ = hold_fc3_ > 0 ? hold_fc3_ : rec_fc3_;
    std::string missing;
    if (check_kind_ && !can_play(env, kind_, &missing)) {
        err = "the record has no draw-1 program for mode(s) " + missing + ", which the forced kind's paths reach "
              "(tools/rec_splice.py variants; fury_scene.h)";
        return false;
    }
    if (check_kind_ && kind_ != 3 && !have_boxes_) { err = "morph and dynamic paths need the clouds' boxes (load_clouds)"; return false; }
    // Exposure (draw 25 fc3, draw 22's gate): adapted every frame from the
    // ladder the last finished frame drew (FuryExposure), from the game's
    // boot value 0; or held at the record's own two values (hold_exposure).
    exposure_ = (hold_exposure_ || expo_off_) && hold_fc3_ > 0 ? hold_fc3_ : rec_fc3_;
    expo_.reset(adapted0_);
    logic_.force_kind(kind_);
    logic_.start(env, seed, height_);
    if (fury_time_on()) fury_time_stage("scene: started (patches checked, the band's phase found, the logic started)");
    return true;
}

void FuryScene::frame_dt(double seconds, bool has_dt, float dt)
{
    if (has_dt) logic_.step(dt);
    else logic_.step();
    update_particles();   // start() checked that every reachable mode has its program
    update_post();

    // The band (func_00044BD0, the render's 0xA9E24) at the game timer's T:
    // the record's phase T0 plus `seconds` (the timer's T since start).
    if (band_) {
        float y[3], v[3];
        fury_band(band_t0_ + seconds, y, v);
        static const int row[8] = { 0, 1, 1, 0, 2, 1, 1, 2 };
        for (uint32_t i = 0; i < 8; i++) {
            float* p = (float*)(band_->verts + i * 48);
            p[1] = y[row[i]];   // position y
            p[5] = v[row[i]];   // texture v
        }
    }

    // The exposure. The game reads the ladder right after queuing it, with
    // no wait (0x41720), so what the CPU finds is what the GPU finished
    // before; here the copy the last frame made at its end (read once its
    // fence signalled, which the caller waits on before frame()), or on the
    // first frame the target as seeded.
    // The exposure toggle off: the adaptation runs on, unseen; the record's
    // fc3 (or hold_exposure's) and gate are drawn.
    if (!hold_exposure_) {
        luma_ = FuryExposure::luma(reader_->read_data(0), read_cols_, read_rows_, read_cols_ * 4);
        expo_.adapt(luma_);
        exposure_ = expo_off_ ? held_fc3_ : expo_.scale();
        const float y = expo_off_ ? rec_gate_y_ : expo_.gate();
        for (int c = 2; gate_ && c <= 5; c++) gate_->ps[c][1] = y;
    }
    resolve_->ps[3][0] = exposure_;

    if (fx_) set_fx(show_fx_ ? logic_.fx_op() : 0, logic_.fx_seed());   // op 0: no step
    // OnEnable's start effect, after the resolve (the frontend's step at
    // 0x6B504, after the backdrop's render).
    if (start_extra_) set_start(draw_start_ && logic_.start_fx_draws() ? logic_.start_fx_op() : 0, logic_.start_fx_seed());
}

// The vertex program's viewport transform, c[512] (scale) and c[513]
// (offset): rsx_draw_engine.c's epilogue over the game's cellGcmSetViewport(x,
// y, w, h, 0, 1) (0x45FDA0: scale w/2, -h/2, 0.5; offset x + w/2, y + h/2,
// 0.5) on a W x H pixel target (the composite: fx_w_ x fx_h_), operation by
// operation in float, as tools/fx_strips.py and fx_quads.py check it against
// the captures.
static void viewport_transform(int x, int y, int w, int h, int W, int H, float t[2][4])
{
    const float half = 0.5f, sx = (float)w * half, sy = (float)h * half;
    const float scale[3] = { sx, -sy, (1.0f - 0.0f) * half };
    const float offset[3] = { sx + (float)x, sy + (float)y, (0.0f + 1.0f) * half };
    const float hw = (float)W * half, hh = (float)H * half;
    t[0][0] = scale[0] / hw; t[0][1] = -(scale[1] / hh); t[0][2] = scale[2]; t[0][3] = 0.0f;
    t[1][0] = (offset[0] - hw) / hw; t[1][1] = -((offset[1] - hh) / hh); t[1][2] = offset[2]; t[1][3] = 0.0f;
}

void FuryScene::set_fx(int op, int32_t seed)
{
    bd_mask_ = 0;
    fx_drawn_ = FuryFxDraw::kNone;
    fx_missing_ = false;
    fx_mask_ = main_bit_ | st_mask_;
    if (!fx_) return;
    // The band follows the sub-effect in the game with the viewport the step
    // left (pin/morph11 draw 512: the last strip's; fx/op0D, op1D: the
    // quad's; op03, op23: the full one the runner sets, 0x46594). Without a
    // step, the recorded one (draw 5's, also the full one).
    float band[2][4];
    memcpy(band, band_tail_, sizeof band);
    bd_mask_ = fill_alts(bd_, op, seed, band, fx_drawn_, fx_missing_);
    if (band_) memcpy(band_->vs[512], band, sizeof band);
    fx_mask_ = bd_mask_ | main_bit_ | st_mask_;
}

void FuryScene::set_start(int op, int32_t seed)
{
    st_mask_ = 0;
    st_drawn_ = FuryFxDraw::kNone;
    st_missing_ = false;
    if (start_extra_) {
        float unused[2][4]{};
        st_mask_ = fill_alts(st_, op, seed, unused, st_drawn_, st_missing_);
    }
    fx_mask_ = bd_mask_ | main_bit_ | st_mask_;
}

uint32_t FuryScene::fill_alts(Alts& a, int op, int32_t seed, float band[2][4], int& drawn, bool& missing)
{
    uint32_t mask = 0;
    const int n = fury_fx_strips(op, fx_w_, fx_h_, fx_buf_, (int)kFxStrips);
    if (n > 0) {
        if (a.strips.draw && n <= (int)kFxStrips) {
            for (int i = 0; i < (int)kFxStrips; i++) {
                Player::Patch& d = *a.strips_p[i];
                if (i < n) {
                    // The quad as recorded: position x, y, 0, 1, then texcoord u, v, 0, 1.
                    for (int k = 0; k < 4; k++) {
                        float* v = (float*)(d.verts + k * 32);
                        v[0] = fx_buf_[i].v[k][0]; v[1] = fx_buf_[i].v[k][1]; v[2] = 0.0f; v[3] = 1.0f;
                        v[4] = fx_buf_[i].v[k][2]; v[5] = fx_buf_[i].v[k][3]; v[6] = 0.0f; v[7] = 1.0f;
                    }
                    const FuryStrip& s = fx_buf_[i];
                    viewport_transform(s.x, s.y, s.w, s.h, fx_w_, fx_h_, (float(*)[4])d.vs[512]);
                } else {
                    // A draw the opcode does not make (250 strips of 501): the
                    // transform puts every vertex at x = y = 2w (w = c[467].y = 1,
                    // checked in start), outside the clip volume, so the quad is
                    // clipped whole and writes no sample: the targets are as if
                    // it were not drawn (no blend, depth or stencil, no side
                    // effect in the program).
                    const float cull[2][4] = { { 0.0f, 0.0f, 0.0f, 0.0f }, { 2.0f, 2.0f, 0.5f, 0.0f } };
                    memcpy(d.vs[512], cull, sizeof cull);
                }
            }
            mask = a.chain_bit | a.strips.bit;
            drawn = FuryFxDraw::kStrips;
        } else {
            missing = true;
        }
        const FuryStrip& s = fx_buf_[n - 1];
        viewport_transform(s.x, s.y, s.w, s.h, fx_w_, fx_h_, band);
    } else {
        const FuryFxDraw d = fury_fx_draw(op, seed, fx_w_, fx_h_);
        if (d.kind == FuryFxDraw::kBlend || d.kind == FuryFxDraw::kLevel) {
            viewport_transform(d.x, d.y, d.w, d.h, fx_w_, fx_h_, band);
            Player::Patch* p = nullptr;
            uint32_t bit = 0;
            if (d.kind == FuryFxDraw::kBlend && a.blend.draw) {
                p = a.blend_p; bit = a.blend.bit;
                const float c[4] = { 0.0f, 0.0f, 0.0f, d.alpha };   // 0x55AB0's colour, (0, 0, 0, a)
                memcpy(p->vs[467], c, sizeof c);
            } else if (d.kind == FuryFxDraw::kLevel && d.level >= 1 && d.level <= 4 && a.level[d.level].draw) {
                p = a.level_p[d.level]; bit = a.level[d.level].bit;
            }
            if (p) {
                memcpy(p->vs[512], band, 2 * sizeof band[0]);   // c[512..513] (band is a pointer here)
                mask = a.chain_bit | bit;
                drawn = d.kind;
            } else {
                missing = true;
            }
        }
    }
    return mask;
}
