// fury_frames: runs the animated background headless (the live path of
// furia-lwp, without a window) and dumps its output.
//   fury_frames <frame.rec> <frame.spv> <fury.envsettings> <frames> <out dir> [every K] [seed]
//               [--fx] [--fx-op <op>] [--fx-seed <seed>]
//               [--recorded] [--points2 <dir>] [--clouds <a>,<b>] [--cloud-switch <frame> <a>,<b>]
//               [--cloud-check] [--models <files or folders>]
// Writes <out dir>/fNNNNN.rgba (u32 w, h, then RGBA rows) every K frames
// (default 60), and the constants of each dumped frame to stdout; then the
// wall time per frame (submit to fence, logic and patches included, dumps
// not) to stderr.
// <frames> 0: one frame with the recording's own values (no logic), which
// must equal fury_replay --draws 25 (the live path against the replay).
//   --fx         the record is spliced (tools/rec_splice.py alts, FuryScene):
//                after draw 5 the chain and the opcode families' alternatives,
//                drawn on frames whose step needs them. With <frames> 0 and no
//                --fx-op, the frame without them.
//   --fx-op <op> (implies --fx) every frame's step forced to opcode <op>
//                (0: none), after the logic's, with the step seed of
//   --fx-seed <seed> (default 0): the draws from fury_fx_strips, fury_fx_draw.
//   --fx-off     (implies --fx) the tray's "Glitch effect" unchecked
//                (FuryScene::show_fx(false)): the logic runs the scripts, no
//                frame draws them, so every frame equals the plain record's.
// With --fx the run also prints how many frames drew each family (strips,
// blend, level quad) and how many needed an alternative the record lacks.
// Clouds (FuryScene::load_clouds): draw 1 is drawn instanced from the .points2
// clouds in --points2 <dir> (default: the envsettings' folder /points2), the
// record's own pair unless
//   --clouds <a>,<b>        cloud A (+0x244) and B (+0x248) from the first frame
//                           (names of the clouds loaded, or indices)
//   --hold <seconds>        the least time a model stays current
//                           (FuryBackdrop::set_hold; default 0, the game's)
//   --morph-wait <seconds>  the least time between morph shots
//                           (FuryBackdrop::set_morph_wait; default 0, the game's)
//   --models <list>         the clouds from these files or folders (commas
//                           between; a folder gives its .points2, recursively,
//                           in the model tree's order), the logic's table all
//                           of them, every one equally likely
//                           (FuryScene::load_models; the wallpaper's set) instead
//                           of the game's 12 of the 19 in --points2. Names:
//                           the files' base names
//   --cloud-switch <f> <a>,<b>  from frame f on (before its logic step); prints
//                           the switch's CPU time and frames f-3..f+3's times
//   --keys-out <file>       the pipelines the build used (Player::keys), raw
//   --premake <file>        such keys made ahead on 8 threads after load
//                           (Player::premake, Android's rebuild): the frames
//                           must equal a run without it
//   --cloud-check           only: the record's draw 1 rebuilt from its own pair
//                           (or --clouds), byte for byte (Player::check_sources);
//                           exit 0 when equal
//   --recorded              the record's expanded vertices, as before clouds.
// With the logic (<frames> > 0) the clouds follow the logic's (+0x244,
// +0x248) unless --clouds or --cloud-switch fixes them.
// Paths and effect modes (fury_scene.h): draw 1 is drawn with the program of
// the logic's mode, the record's draw 1 or one of its variants
// (tools/rec_splice.py variants).
//   --kind static|morph|dynamic|any   PickPath's forced kind (default static, as
//                           --fury-bg-pin; any: the game's rand() % 3). Refused
//                           when the record lacks a mode the kind's paths reach.
//   --at static|morph|dynamic <path> <frame> <a> <b>   with <frames> 0: one
//                           frame, draw 1 (program, constants, clouds a and b)
//                           from the logic at that path and frame, as
//                           fury_logic --at; every other value the record's
// Exposure (FuryScene, fury_logic.h FuryExposure): adapted every frame from
// the luminance ladder the previous frame left, from 0, unless
//   --hold-exposure [fc3]   draw 25's fc3 and draw 22's gate held at the
//                           record's values (what <frames> 0 draws too); with
//                           fc3, that fc3 and the record's gate (the build
//                           before: 3.61 at 720p)
//   --adapted0 <a>          the adapted value at start
//   --exposure-trace <file> per frame: frame, the luma read, adapted, fc3,
//                           the gate, then the luma of the read this frame
//                           left (what the next frame reads), the logic's
//                           kind, path and frame; for <frames> 0 the
//                           record's values and its own read
// Music (fury_logic.h FuryBandFile; without it, the pin):
//   --bands <file>          the sound system's bands per frame: a FURYEQB1 table
//                           as the wallpaper's menu theme (frame f's sound
//                           update at t = f/60, dt 1/60), or an eq_record.py
//                           frames.bin (frame f: record f - 1's s+0x24)
//   --music-trace <file>    per frame: frame, musicPulse, the widget's bands
//                           10-12
//   --timeline <file>       per frame: frame, the logic's kind, path, mode, clip
//                           frame and frames, clouds (+0x244, +0x248),
//                           brightness, musicPulse, m, the glow byte drawn, fc3,
//                           adapted, the script's opcode and draws
//                           (tools/timeline_compare.py)
// The glow and the wave (FuryScene, fury_logic.h fury_glow_color,
// fury_wave_pivot):
//   --post-trace <file>     per frame: frame, m (g+0x1770) bits, the logic's
//                           blend colour, the byte drawn, the pivot's x, y bits
//   --post-check            with --at: the logic's glow byte and draw 4 (the
//                           music settled at the pin's base, as the pinned
//                           captures hold it) against the record's draw 3
//                           constants and draw 4 vertices; one line each,
//                           EQUAL or DIFFERENT (exit 1). The frame drawn keeps
//                           the record's values.
// The start and the frame clock:
//   --no-start-fx           OnEnable's start effect not run (FuryBackdrop::
//                           set_start_fx): the sequence as before it was modelled
//   --start-fx              (implies --fx) OnEnable's start effect drawn, on a
//                           record that holds its draws after draw 25
//                           (FuryScene::has_start_fx; fx/modes_fx_start): its
//                           chain from draw 25's output and its opcode into it,
//                           on the frames its slot steps. Without it the slot
//                           is stepped, not drawn (as before)
//   --start-op <op>         (implies --start-fx) every frame's start-effect step
//   --start-seed <seed>     forced to <op> (0: none) with that step seed, after
//                           the logic's (as --fx-op, --fx-seed)
//   the band's clock is the game timer stepped 1/60 (0x3C888889) a frame
//                           (FuryGameClock); stderr says whether the record's band
//                           is fury_band's at some T (EQUAL / DIFFERENT)
//   --hash <K> <file>       every K frames: frame and an FNV-1a 64 hash of the
//                           output (read back through <file>.rgba, removed at the
//                           end): run-to-run determinism without dumps
// Effect toggles (fury_scene.h FuryEffects; all on by default):
//   --effects <ini>         [effects] and [display] glitch of a settings.ini
//   --effect <key>=0|1      one key (after --effects, if both: in order)
//   music=0 ignores --bands (the pin); glitch=0 as --fx-off; start_effect=0
//   leaves --start-fx's draws out.
//   --colours <spec>        the particles' colours (fury_logic.h FuryColours):
//                           game (the default), hue:<degrees>,
//                           custom:<h>/<s>/<h>/<s> or custom:#rrggbb/#rrggbb
//                           (particles, then ramp); --effects reads [colours]
//                           too; in --effects-at, colours=<spec> (in place)
//   --colour-k <k0,..,k11>  the per-hue factors at 0, 30, .. 330 degrees in
//                           place of the built-in table (for fitting it)
//   --effects-at <f> <spec> from frame f on (before its step), as the wallpaper's
//                           settings window applies them live: <spec> "default"
//                           or key=0|1[,key=0|1...] over the keys in force;
//                           glow, band, scanlines, bloom by a new player and
//                           scene that take the old ones' state, the rest in
//                           place (FuryScene::update_effects); repeatable
//   --keep-depth            draw 1 keeps its depth attachment though its test cannot
//                           fail (Player::drop_dead_depth(false)), as before 12-04
//   --no-merge              each strip run drawn a pass a draw, as before 12-03
//                           (FuryScene::merge_strips(false); stderr says what merged)
//   --no-twin-clear         a cleared target's twin made at its first antialiased
//                           draw and converted there, as before 12-04
//                           (Player::twin_clear(false))
//   --keep-load             every draw loads its target, as before 12-04
//                           (Player::dont_care_loads(false); stderr says which
//                           draws load DONT_CARE and why the others not)
//   --keep-history          the bloom history (Photo Mode's motion blur, weighed
//                           0 by draw 25) drawn and carried as recorded; by
//                           default left out when the record shows it dead
//                           (FuryScene::keep_history; stderr says which)
//   --consts <file>         per frame: "frame <f> mode <m>", then the registers
//                           of draw 1 the logic writes for that mode
//                           (FuryBackdrop::constant_registers), as uploaded to
//                           the variant drawn, as bits and values (fury_logic's
//                           format)
// The run ends with the frame time (submit to fence) per effect mode and on
// the frames whose mode or clouds changed, and the CPU time of
// FuryScene::frame (the logic, the variant and cloud selection, the patches).
#include "fury_models.h"
#include "fury_scene.h"

#include <windows.h>
#include <shellapi.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// "a,b": the two names (resolved once the clouds are loaded: FuryScene::cloud_index).
static bool pair_arg(const char* s, std::string& a, std::string& b)
{
    const char* comma = strchr(s, ',');
    if (!comma) return false;
    a.assign(s, comma); b = comma + 1;
    return !a.empty() && !b.empty();
}

// --models <list>: commas between files or folders (each folder's models,
// recursively, in the model tree's order). From the wide command line, so
// any file name works.
static bool models_arg(int index, std::vector<std::wstring>& files, std::vector<std::string>& labels)
{
    int n = 0;
    wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!w || index >= n) { if (w) LocalFree(w); return false; }
    const std::wstring list = w[index];
    LocalFree(w);
    size_t at = 0;
    while (at <= list.size()) {
        const size_t c = list.find(L',', at);
        const std::wstring item = list.substr(at, c == std::wstring::npos ? std::wstring::npos : c - at);
        if (!item.empty()) {
            const std::vector<std::wstring> f = fury_models_expand(item, &labels);
            if (f.empty()) fprintf(stderr, "fury_frames: --models: %s: no model there\n", fury_utf8(item).c_str());
            files.insert(files.end(), f.begin(), f.end());
        }
        if (c == std::wstring::npos) break;
        at = c + 1;
    }
    return !files.empty();
}

// --effects-at: from frame `frame` on (before its step), the effects `spec`
// over the ones in force: "default" (all on) or key=0|1 pairs, commas between.
struct EffSwitch { int frame = 0; std::string spec; };
static bool apply_spec(FuryEffects& e, const std::string& spec)
{
    if (spec == "default") { e = FuryEffects(); return true; }
    size_t at = 0;
    while (at <= spec.size()) {
        const size_t comma = spec.find(',', at);
        const std::string kv = spec.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        const size_t eq = kv.find('=');
        if (eq != std::string::npos && kv.compare(0, eq, "colours") == 0) {   // colours=<FuryColours spec>
            if (!e.colours.parse(kv.substr(eq + 1))) return false;
        } else if (eq == std::string::npos || !e.set(kv.substr(0, eq), atoi(kv.c_str() + eq + 1) != 0)) return false;
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return true;
}

int main(int argc, char** argv)
{
    bool fx = false, fx_off = false, recorded = false, check = false, hold = false, post_check = false, keep_history = false;
    bool no_merge = false, keep_depth = false, no_twin_clear = false, keep_load = false;
    std::string post_path, timeline_path, hash_path, consts_path;
    int hash_every = 1;
    bool no_start_fx = false, start_fx = false;
    int start_op = -1;
    int32_t start_seed = 0;
    int fx_op = -1, m = 1, ca = -1, cb = -1, sw_frame = 0, sa = -1, sb = -1, models_at = 0;
    std::string keys_out, premake_from;   // --keys-out, --premake (Player::premake's test)
    std::string ca_s, cb_s, sa_s, sb_s, at_a_s, at_b_s;
    int32_t fx_seed = 0;
    float adapted0 = 0, hold_fc3 = 0, model_hold = 0, morph_wait = 0;
    std::string points2, trace_path, bands_path, music_path;
    FuryEffects eff;   // --effects, --effect: all on unless given
    std::vector<EffSwitch> switches;   // --effects-at
    int kind = 3, at_kind = -1, at_path = 0, at_frame = 0, at_a = -1, at_b = -1;
    auto kind_of = [](const char* s) {
        return !strcmp(s, "static") ? 3 : !strcmp(s, "morph") ? 1 : !strcmp(s, "dynamic") ? 2 : !strcmp(s, "any") ? 0 : -1;
    };
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--kind") && i + 1 < argc) {
            kind = kind_of(argv[++i]);
            if (kind < 0) { fprintf(stderr, "fury_frames: --kind %s: static, morph, dynamic or any\n", argv[i]); return 2; }
        } else if (!strcmp(argv[i], "--at") && i + 5 < argc) {
            const int k = kind_of(argv[i + 1]);
            at_kind = k == 1 ? FuryBackdrop::kMorph : k == 2 ? FuryBackdrop::kDynamic : FuryBackdrop::kStatic;
            at_path = atoi(argv[i + 2]); at_frame = atoi(argv[i + 3]);
            at_a_s = argv[i + 4]; at_b_s = argv[i + 5];
            if (k < 1) {
                fprintf(stderr, "fury_frames: --at static|morph|dynamic <path> <frame> <cloud a> <cloud b>\n");
                return 2;
            }
            i += 5;
        }
        else if (!strcmp(argv[i], "--fx")) fx = true;
        else if (!strcmp(argv[i], "--fx-off")) fx = fx_off = true;
        else if (!strcmp(argv[i], "--fx-op") && i + 1 < argc) { fx = true; fx_op = (int)strtol(argv[++i], nullptr, 0); }
        else if (!strcmp(argv[i], "--fx-seed") && i + 1 < argc) fx_seed = (int32_t)strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--recorded")) recorded = true;
        else if (!strcmp(argv[i], "--hold-exposure")) {
            hold = true;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') hold_fc3 = (float)atof(argv[++i]);
        }
        else if (!strcmp(argv[i], "--adapted0") && i + 1 < argc) adapted0 = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--exposure-trace") && i + 1 < argc) trace_path = argv[++i];
        else if (!strcmp(argv[i], "--bands") && i + 1 < argc) bands_path = argv[++i];
        else if (!strcmp(argv[i], "--music-trace") && i + 1 < argc) music_path = argv[++i];
        else if (!strcmp(argv[i], "--post-trace") && i + 1 < argc) post_path = argv[++i];
        else if (!strcmp(argv[i], "--timeline") && i + 1 < argc) timeline_path = argv[++i];
        else if (!strcmp(argv[i], "--hash") && i + 2 < argc) { hash_every = atoi(argv[++i]); hash_path = argv[++i]; }
        else if (!strcmp(argv[i], "--no-start-fx")) no_start_fx = true;
        else if (!strcmp(argv[i], "--start-fx")) fx = start_fx = true;
        else if (!strcmp(argv[i], "--start-op") && i + 1 < argc) { fx = start_fx = true; start_op = (int)strtol(argv[++i], nullptr, 0); }
        else if (!strcmp(argv[i], "--start-seed") && i + 1 < argc) start_seed = (int32_t)strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--post-check")) post_check = true;
        else if (!strcmp(argv[i], "--keep-history")) keep_history = true;
        else if (!strcmp(argv[i], "--no-merge")) no_merge = true;
        else if (!strcmp(argv[i], "--keep-depth")) keep_depth = true;
        else if (!strcmp(argv[i], "--no-twin-clear")) no_twin_clear = true;
        else if (!strcmp(argv[i], "--keep-load")) keep_load = true;
        else if (!strcmp(argv[i], "--consts") && i + 1 < argc) consts_path = argv[++i];
        else if (!strcmp(argv[i], "--effects") && i + 1 < argc) {
            if (!eff.load_ini(argv[++i])) { fprintf(stderr, "fury_frames: --effects %s: cannot read\n", argv[i]); return 2; }
        } else if (!strcmp(argv[i], "--effect") && i + 1 < argc) {
            const char* s = argv[++i];
            const char* eq = strchr(s, '=');
            if (!eq || !eff.set(std::string(s, eq), atoi(eq + 1) != 0)) {
                fprintf(stderr, "fury_frames: --effect %s: <key>=0|1, a key of settings.ini [effects]\n", s);
                return 2;
            }
        } else if (!strcmp(argv[i], "--colour-k") && i + 1 < argc) {
            double k[12];
            const char* s = argv[++i];
            int n = 0;
            for (char* end = nullptr; n < 12; n++, s = end + (*end == ',')) {
                k[n] = strtod(s, &end);
                if (end == s || !(k[n] > 0.0)) break;
            }
            if (n != 12) { fprintf(stderr, "fury_frames: --colour-k: 12 factors, commas between\n"); return 2; }
            fury_colours_set_table(k);
        } else if (!strcmp(argv[i], "--colours") && i + 1 < argc) {
            if (!eff.colours.parse(argv[++i])) {
                fprintf(stderr, "fury_frames: --colours %s: game, hue:<deg>, custom:<h>/<s>/<h>/<s> or custom:#rrggbb/#rrggbb\n", argv[i]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--effects-at") && i + 2 < argc) {
            EffSwitch w;
            w.frame = atoi(argv[++i]);
            w.spec = argv[++i];
            FuryEffects probe;
            if (w.frame < 1 || !apply_spec(probe, w.spec)) {
                fprintf(stderr, "fury_frames: --effects-at %d %s: <frame >= 1> default|<key>=0|1[,<key>=0|1...]\n", w.frame,
                        w.spec.c_str());
                return 2;
            }
            switches.push_back(w);
        }
        else if (!strcmp(argv[i], "--cloud-check")) check = true;
        else if (!strcmp(argv[i], "--points2") && i + 1 < argc) points2 = argv[++i];
        else if (!strcmp(argv[i], "--models") && i + 1 < argc) models_at = ++i;
        else if (!strcmp(argv[i], "--keys-out") && i + 1 < argc) keys_out = argv[++i];
        else if (!strcmp(argv[i], "--premake") && i + 1 < argc) premake_from = argv[++i];
        else if (!strcmp(argv[i], "--hold") && i + 1 < argc) model_hold = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--morph-wait") && i + 1 < argc) morph_wait = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--clouds") && i + 1 < argc) {
            if (!pair_arg(argv[++i], ca_s, cb_s)) { fprintf(stderr, "fury_frames: --clouds %s: two clouds a,b\n", argv[i]); return 2; }
        } else if (!strcmp(argv[i], "--cloud-switch") && i + 2 < argc) {
            sw_frame = atoi(argv[++i]);
            if (!pair_arg(argv[++i], sa_s, sb_s)) { fprintf(stderr, "fury_frames: --cloud-switch %s: two clouds a,b\n", argv[i]); return 2; }
        }
        else argv[m++] = argv[i];
    }
    argc = m;
    if (argc < 6) {
        fprintf(stderr, "usage: fury_frames <frame.rec> <frame.spv> <fury.envsettings> <frames> <out dir> [every K] [seed]"
                        " [--fx] [--fx-op <op>] [--fx-seed <seed>] [--fx-off] [--recorded] [--points2 <dir>]"
                        " [--clouds a,b] [--cloud-switch <frame> a,b] [--cloud-check]\n");
        return 2;
    }
    const int n = atoi(argv[4]), every = argc > 6 ? atoi(argv[6]) : 60;
    if (at_kind >= 0 && n != 0) { fprintf(stderr, "fury_frames: --at draws one frame: <frames> 0\n"); return 2; }
    if (post_check && at_kind < 0) { fprintf(stderr, "fury_frames: --post-check needs --at\n"); return 2; }
    const uint32_t seed = argc > 7 ? (uint32_t)strtoul(argv[7], nullptr, 0) : FuryBackdrop::kPortSeed;
    if (points2.empty()) {
        const std::string e = argv[3];
        const size_t cut = e.find_last_of("\\/");
        points2 = (cut == std::string::npos ? std::string(".") : e.substr(0, cut)) + "/points2";
    }
    std::vector<std::wstring> model_files;
    std::vector<std::string> model_names;
    if (models_at && !models_arg(models_at, model_files, model_names)) { fprintf(stderr, "fury_frames: --models: no model\n"); return 2; }
    std::string err;
    FuryEnv env;
    if (!env.load(argv[3], err)) { fprintf(stderr, "fury_frames: %s\n", err.c_str()); return 1; }
    FuryBandFile band_file;
    if (!bands_path.empty() && !band_file.load(bands_path, err)) { fprintf(stderr, "fury_frames: %s\n", err.c_str()); return 1; }
    Gpu gpu;
    if (!gpu.init(false, err)) { fprintf(stderr, "fury_frames: %s\n", err.c_str()); return 1; }
    int rc = 0;
    {
        // Pointers: --effects-at may replace both (a shape key, FuryScene::shape_differs).
        std::unique_ptr<Player> player_up(new Player(gpu));
        std::unique_ptr<FuryScene> scene_up(new FuryScene);
        Player* player = player_up.get();
        FuryScene* scene = scene_up.get();
        scene->set_effects(eff);
        scene->keep_history(keep_history);
        scene->merge_strips(!no_merge);
        player->drop_dead_depth(!keep_depth);
        player->twin_clear(!no_twin_clear);
        player->dont_care_loads(!keep_load);
        {
            std::string off;
            for (int i = 0; FuryEffects::kKeys[i]; i++)
                if (!eff.get(FuryEffects::kKeys[i])) off += std::string(" ") + FuryEffects::kKeys[i];
            if (!off.empty()) fprintf(stderr, "fury_frames: effects off:%s\n", off.c_str());
            if (eff.colours.mode != FuryColours::kGame) fprintf(stderr, "fury_frames: colours %s\n", eff.colours.spec().c_str());
        }
        // The names as kFuryCloudNames knows them (--recorded); the clouds
        // loaded resolve them again below.
        {
            const struct { const std::string* s; int* v; } given[] = { { &ca_s, &ca }, { &cb_s, &cb }, { &sa_s, &sa },
                                                                     { &sb_s, &sb }, { &at_a_s, &at_a }, { &at_b_s, &at_b } };
            for (const auto& p : given) if (!p.s->empty()) *p.v = fury_cloud_index(p.s->c_str());
        }
        bool ok = player->load(argv[1], argv[2], err, kLiveRing);
        if (ok && !premake_from.empty()) {   // --premake: the keys file's pipelines made ahead, on 8 threads
            std::vector<Player::PipeKey> k;
            if (FILE* f = fopen(premake_from.c_str(), "rb")) {
                Player::PipeKey one;
                while (fread(&one, sizeof one, 1, f) == 1) k.push_back(one);
                fclose(f);
            }
            player->premake(k, 8);   // joined at the player's prepare
            fprintf(stderr, "fury_frames: --premake: %zu keys read\n", k.size());
        }
        if (ok && !recorded) {
            std::string skipped;
            ok = model_files.empty() ? scene->load_clouds(*player, points2, err)
                                     : scene->load_models(*player, model_files, model_names, skipped, err);
            if (!skipped.empty()) fprintf(stderr, "fury_frames: --models: left out:\n%s", skipped.c_str());
            if (ok && !model_files.empty()) {
                fprintf(stderr, "fury_frames: --models: %d models, every one equally likely:", scene->clouds());
                for (int i = 0; i < scene->clouds(); i++) fprintf(stderr, " %s", scene->cloud_name(i));
                fprintf(stderr, "\n");
            }
            if (ok) {
                fprintf(stderr, "fury_frames: draw 1 instanced; the record's clouds: A %s, B %s\n",
                        scene->recorded_cloud_a() >= 0 ? scene->cloud_name(scene->recorded_cloud_a()) : "(none of the set)",
                        scene->recorded_cloud_b() >= 0 ? scene->cloud_name(scene->recorded_cloud_b()) : "(no attribute 5)");
                // the names given, as the clouds loaded know them
                auto idx = [&](const std::string& s, int& out) {
                    if (s.empty()) return true;
                    out = scene->cloud_index(s.c_str());
                    if (out < 0) fprintf(stderr, "fury_frames: unknown cloud %s\n", s.c_str());
                    return out >= 0;
                };
                ok = idx(ca_s, ca) && idx(cb_s, cb) && idx(sa_s, sa) && idx(sb_s, sb) && idx(at_a_s, at_a) && idx(at_b_s, at_b);
                if (!ok) err = "a cloud named is not loaded";
                if (ok && ca >= 0) scene->set_clouds(ca, cb);
            }
            if (ok && check) {
                std::string report;
                const bool same = player->check_sources((uint32_t)scene->cloud_a(), (uint32_t)scene->cloud_b(), report);
                printf("cloud check, A %s, B %s: %s: %s\n", scene->cloud_name(scene->cloud_a()), scene->cloud_name(scene->cloud_b()),
                       report.c_str(), same ? "EQUAL" : "DIFFERENT");
                rc = same ? 0 : 1;
            }
        }
        scene->set_kind(kind, n > 0);   // <frames> 0 draws no logic frame (--at: its own check)
        scene->logic().set_hold(model_hold);   // --hold (FuryBackdrop::set_hold; 0 the game's)
        scene->logic().set_morph_wait(morph_wait);   // --morph-wait (FuryBackdrop::set_morph_wait; 0 the game's)
        scene->logic().set_start_fx(!no_start_fx);
        scene->hold_exposure(hold, hold_fc3);
        scene->set_adapted0(adapted0);
        FILE* trace = trace_path.empty() ? nullptr : fopen(trace_path.c_str(), "w");
        if (trace) fprintf(trace, "frame luma adapted fc3 gate next_luma kind path path_frame\n");
        FILE* music = music_path.empty() ? nullptr : fopen(music_path.c_str(), "w");
        if (music) fprintf(music, "frame pulse b10 b11 b12\n");
        FILE* post = post_path.empty() ? nullptr : fopen(post_path.c_str(), "w");
        if (post) fprintf(post, "frame m glow byte pivot_x pivot_y\n");
        FILE* timeline = timeline_path.empty() ? nullptr : fopen(timeline_path.c_str(), "w");
        FILE* hash = hash_path.empty() ? nullptr : fopen(hash_path.c_str(), "w");
        FILE* consts = consts_path.empty() ? nullptr : fopen(consts_path.c_str(), "w");
        const std::string hash_tmp = hash_path + ".rgba";
        if (timeline)
            fprintf(timeline, "frame kind path mode path_frame frames cloud next brightness pulse m glow fc3 adapted fx_op fx_draws\n");
        auto bits = [](float x) { uint32_t u; memcpy(&u, &x, 4); return u; };
        if (check && ok && !recorded) {
            // the check alone
        } else if (!ok || !scene->prepare(*player, fx, err) || !scene->start(*player, env, seed, err)) {
            fprintf(stderr, "fury_frames: %s\n", err.c_str());
            rc = 1;
        } else {
            if (!premake_from.empty())
                fprintf(stderr, "fury_frames: --premake: %u made ahead, %u of them not asked for by the build (destroyed)\n",
                        player->premade(), player->premade_unused());
            if (!keys_out.empty()) {   // --keys-out: the pipelines this build used (Player::keys)
                if (FILE* f = fopen(keys_out.c_str(), "wb")) {
                    fwrite(player->keys().data(), sizeof(Player::PipeKey), player->keys().size(), f);
                    fclose(f);
                }
                fprintf(stderr, "fury_frames: --keys-out: %zu keys\n", player->keys().size());
            }
            fprintf(stderr, "fury_frames: %s\n", scene->history_note().c_str());
            fprintf(stderr, "fury_frames: draw 1's programs, by mode:");
            for (int k = 0; k < scene->variants(); k++) fprintf(stderr, " %d", scene->mode_of_variant(k));
            fprintf(stderr, "\n");
            fprintf(stderr, "fury_frames: the record's band (draw 6) is fury_band's at T0 %.17g: %s\n", scene->band_t0(),
                    scene->band_exact() ? "EQUAL" : "DIFFERENT");
            if (start_fx && !scene->has_start_fx()) {
                fprintf(stderr, "fury_frames: --start-fx: the record has no start-effect draws after draw 25\n");
                rc = 1;
            }
            scene->draw_start_fx(start_fx && eff.start_effect);
            if (n) fprintf(stderr, "fury_frames: OnEnable's start effect: script %d (%s)\n", scene->logic().start_fx_script(),
                           start_fx ? "drawn" : "not drawn");
            FuryGameClock clock;
            VkFence fence;
            VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            vkCreateFence(gpu.device, &fi, nullptr, &fence);
            int with_fx = 0, with_start = 0, kinds[5] = {}, missing = 0;
            double busy = 0, busy_kind[5] = {}, sw_cpu = 0;
            std::vector<double> times;
            std::vector<VkCommandBuffer> cmds(player->max_commands());
            scene->show_fx(!fx_off && eff.glitch);
            // Per effect mode (0..11) and on change frames: frames, GPU+CPU
            // time (submit to fence), CPU time of scene->frame.
            struct Acc { int n = 0; double t = 0, tmax = 0, cpu = 0, cpu_max = 0;
                         void add(double a, double c) { n++; t += a; tmax = a > tmax ? a : tmax; cpu += c; cpu_max = c > cpu_max ? c : cpu_max; } };
            Acc by_mode[12], at_change, steady;
            int prev_var = scene->variant(), prev_a = scene->cloud_a(), prev_b = scene->cloud_b(), prev_kind = -1, prev_path = -1;
            int mode_changes = 0, cloud_changes = 0, path_changes = 0, kind_frames[3] = {};
            bool post_fail = false;
            if (at_kind >= 0 && !scene->force_path(at_kind, at_path, at_frame, at_a, at_b)) {
                fprintf(stderr, "fury_frames: --at: the record has no program for that path's mode %d\n", scene->logic().mode());
                rc = 1;
            } else if (at_kind >= 0) {
                fprintf(stderr, "fury_frames: --at: path %d frame %d, mode %d: variant %d, clouds %s, %s\n", at_path, at_frame,
                        scene->logic().mode(), scene->variant(), scene->cloud_name(scene->cloud_a()), scene->cloud_name(scene->cloud_b()));
                if (post_check) {
                    const FuryBackdrop& L = scene->logic();
                    const uint32_t c = L.glow_color(), rb = scene->recorded_glow_byte();
                    const bool glow_eq = c == (rb << 16 | rb << 8 | rb);
                    printf("post check glow: logic %08x (m %08x), record byte %u: %s\n", c, bits(L.glow_mean()), rb,
                           glow_eq ? "EQUAL" : "DIFFERENT");
                    float p[2], v[16][8];
                    const bool have = L.wave_pivot(p);
                    if (have) fury_wave_vertices(p, v);
                    const float (*r)[8] = scene->recorded_wave();
                    const bool wave_eq = have && !memcmp(v, r, sizeof v);
                    if (have)
                        printf("post check wave: logic pivot %08x %08x (%.9g %.9g), record %08x %08x (%.9g %.9g), difference %.9g %.9g: %s\n",
                               bits(p[0]), bits(p[1]), p[0], p[1], bits(r[1][0]), bits(r[1][1]), r[1][0], r[1][1],
                               r[1][0] - p[0], r[1][1] - p[1], wave_eq ? "EQUAL" : "DIFFERENT");
                    else
                        printf("post check wave: the logic gives no pivot (no cloud boxes, or w == 0): DIFFERENT\n");
                    post_fail = !glow_eq || !wave_eq;
                }
            }
            for (int f = 1; rc == 0 && f <= (n ? n : 1); f++) {
                const auto t0 = std::chrono::steady_clock::now();
                if (sw_frame && f == sw_frame) {
                    scene->set_clouds(sa, sb);
                    sw_cpu = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                }
                // --effects-at: the wallpaper's live change (its settings window's
                // Apply): in place, or a new player and scene for a shape key.
                for (const EffSwitch& w : switches) {
                    if (w.frame != f) continue;
                    FuryEffects e = eff;
                    apply_spec(e, w.spec);
                    const auto s0 = std::chrono::steady_clock::now();
                    const bool shape = FuryScene::shape_differs(e, scene->effects());
                    if (!shape) {
                        scene->update_effects(e);
                    } else {
                        std::unique_ptr<Player> np(new Player(gpu));
                        std::unique_ptr<FuryScene> ns(new FuryScene);
                        ns->set_effects(e);
                        ns->keep_history(keep_history);
                        ns->merge_strips(!no_merge);
                        np->drop_dead_depth(!keep_depth);
                        np->twin_clear(!no_twin_clear);
                        np->dont_care_loads(!keep_load);
                        bool ok2 = np->load(argv[1], argv[2], err, kLiveRing);
                        std::string skipped;
                        if (ok2 && !recorded)
                            ok2 = model_files.empty() ? ns->load_clouds(*np, points2, err)
                                                      : ns->load_models(*np, model_files, model_names, skipped, err);
                        ns->set_kind(kind, n > 0);
                        ns->logic().set_hold(model_hold);
                        ns->logic().set_morph_wait(morph_wait);
                        ns->logic().set_start_fx(!no_start_fx);
                        ns->hold_exposure(hold, hold_fc3);
                        ns->set_adapted0(adapted0);
                        ok2 = ok2 && ns->prepare(*np, fx, err) && ns->start(*np, env, seed, err);
                        if (ok2) ns->adopt(*scene);
                        ok2 = ok2 && np->adopt_targets(*player, err);
                        if (!ok2) { fprintf(stderr, "fury_frames: --effects-at %d: %s\n", f, err.c_str()); rc = 1; break; }
                        scene_up = std::move(ns);   // the old scene first (it points into the old player)
                        player_up = std::move(np);
                        scene = scene_up.get(); player = player_up.get();
                        cmds.resize(player->max_commands());
                    }
                    eff = e;
                    scene->show_fx(!fx_off && eff.glitch);
                    scene->draw_start_fx(start_fx && eff.start_effect);
                    fprintf(stderr, "fury_frames: frame %d: effects %s (%s, %.1f ms)\n", f, w.spec.c_str(),
                            shape ? "new player and scene" : "in place",
                            1e3 * std::chrono::duration<double>(std::chrono::steady_clock::now() - s0).count());
                }
                if (rc) break;
                if (n && !bands_path.empty() && eff.music) {   // music off: the pin
                    float bands[16];
                    band_file.bands(f - 1, f / 60.0, 1.0f / 60.0f, bands);
                    scene->logic().set_bands(bands);
                }
                // The game timer at a steady 1/60 (0x3C888889) a frame: the
                // band's clock (FuryGameClock).
                if (n) { clock.tick_dt(1.0f / 60.0f); scene->frame(clock.t()); }
                if (music && n) {
                    const float* wb = scene->logic().widget_bands();
                    fprintf(music, "%d %.9g %.9g %.9g %.9g\n", f, scene->logic().music_pulse(), wb[10], wb[11], wb[12]);
                }
                if (post && n)
                    fprintf(post, "%d %08x %08x %u %08x %08x\n", f, bits(scene->logic().glow_mean()), scene->logic().glow_color(),
                            scene->glow_byte(), bits(scene->wave_pivot()[0]), bits(scene->wave_pivot()[1]));
                if (timeline && n) {
                    const FuryBackdrop& L = scene->logic();
                    fprintf(timeline, "%d %d %d %d %d %d %d %d %.9g %.9g %.9g %u %.9g %.9g %d %d\n", f, L.kind(), L.path(),
                            L.mode(), L.frame(), L.frames(), L.cloud(), L.next_cloud(), L.brightness(), L.music_pulse(),
                            L.glow_mean(), scene->glow_byte(), scene->exposure(), scene->exposure_adapted(), L.fx_op(),
                            L.fx_draws());
                }
                const double cpu = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (consts && scene->particle_vs()) {
                    const float (*c)[4] = scene->particle_vs();
                    int regs[32];
                    const int nr = scene->logic().constant_registers(regs);
                    fprintf(consts, "frame %d mode %d\n", n ? f : 0, scene->logic().mode());
                    for (int i = 0; i < nr; i++) {
                        const int r = regs[i];
                        fprintf(consts, "c[%d] %08x %08x %08x %08x  %.9g %.9g %.9g %.9g\n", r, bits(c[r][0]), bits(c[r][1]),
                                bits(c[r][2]), bits(c[r][3]), c[r][0], c[r][1], c[r][2], c[r][3]);
                    }
                }
                if (fx_op >= 0) scene->force_fx(fx_op, fx_seed);
                if (start_op >= 0) scene->force_start_fx(start_op, start_seed);
                with_start += scene->start_fx_on();
                VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
                si.commandBufferCount = scene->commands(*player, cmds.data()); si.pCommandBuffers = cmds.data();
                with_fx += scene->fx_on();
                kinds[scene->fx_drawn()]++;
                missing += scene->fx_missing();
                vkQueueSubmit(gpu.queue, 1, &si, fence);
                vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX);
                vkResetFences(gpu.device, 1, &fence);
                const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (trace)
                    fprintf(trace, "%d %.9g %.9g %.9g %.9g %.9g %d %d %d\n", n ? f : 0, n ? scene->exposure_luma() : 0.0,
                            n ? scene->exposure_adapted() : 0.0, scene->exposure(), scene->exposure_gate(), scene->read_luma(),
                            scene->logic().kind(), scene->logic().path(), scene->logic().frame());
                busy += dt;
                busy_kind[scene->fx_drawn()] += dt;
                times.push_back(dt);
                const FuryBackdrop& L = scene->logic();
                const bool var_changed = scene->variant() != prev_var;
                const bool clouds_changed = scene->cloud_a() != prev_a || scene->cloud_b() != prev_b;
                mode_changes += var_changed; cloud_changes += clouds_changed;
                if (n && (L.kind() != prev_kind || L.path() != prev_path) && f > 1) path_changes++;
                if (n) kind_frames[L.kind()]++;
                if (n && (var_changed || clouds_changed))
                    fprintf(stderr, "fury_frames: frame %d: %s%s%s -> mode %d, clouds %s, %s: scene->frame CPU %.1f us, submit to fence %.3f ms\n",
                            f, var_changed ? "program" : "", var_changed && clouds_changed ? " and " : "", clouds_changed ? "clouds" : "",
                            scene->variant_mode(), scene->cloud_name(scene->cloud_a()), scene->cloud_name(scene->cloud_b()), 1e6 * cpu, 1e3 * dt);
                if (var_changed || clouds_changed) at_change.add(dt, cpu);
                else steady.add(dt, cpu);
                by_mode[scene->variant_mode()].add(dt, cpu);
                prev_var = scene->variant(); prev_a = scene->cloud_a(); prev_b = scene->cloud_b();
                prev_kind = L.kind(); prev_path = L.path();
                if (hash && n && f % hash_every == 0) {
                    // the output read back through a scratch file, FNV-1a 64 over its bytes
                    player->readback(*player->output(), hash_tmp);
                    uint64_t h = 1469598103934665603ull;
                    if (FILE* t = fopen(hash_tmp.c_str(), "rb")) {
                        static std::vector<unsigned char> buf(1 << 20);
                        size_t got;
                        while ((got = fread(buf.data(), 1, buf.size(), t)) > 0)
                            for (size_t i = 0; i < got; i++) h = (h ^ buf[i]) * 1099511628211ull;
                        fclose(t);
                    }
                    fprintf(hash, "%d %016llx\n", f, (unsigned long long)h);
                }
                if (!n || f % every == 0) {
                    char path[1024];
                    snprintf(path, sizeof path, "%s/f%05d.rgba", argv[5], f);
                    player->readback(*player->output(), path);
                    printf("frame %d: path %d at %d/%d, fx op %#x seed %08x%s", f, L.path(), L.frame(),
                           L.frames(), L.fx_op(), (uint32_t)L.fx_seed(), scene->fx_on() ? " (segment drawn)" : "");
                    if (L.start_fx_draws() || scene->start_fx_on())
                        printf(", start effect op %#x seed %08x (%s)", start_op >= 0 ? start_op : L.start_fx_op(),
                               (uint32_t)(start_op >= 0 ? start_seed : L.start_fx_seed()), scene->start_fx_on() ? "drawn" : "not drawn");
                    if (L.kind() != FuryBackdrop::kStatic || scene->variant_mode() != 2)
                        printf(", %s mode %d", L.kind() == FuryBackdrop::kMorph ? "morph" : L.kind() == FuryBackdrop::kDynamic ? "dynamic" : "static",
                               scene->variant_mode());
                    if (scene->instanced())
                        printf(", clouds %s, %s (%u points)", scene->cloud_name(scene->cloud_a()), scene->cloud_name(scene->cloud_b()),
                               player->instances());
                    printf("\n");
                }
            }
            const int frames = n ? n : 1;
            fprintf(stderr, "fury_frames: %d frames, %d with the segment; %.3f ms a frame\n", frames, with_fx,
                    1e3 * busy / frames);
            if (start_fx) fprintf(stderr, "fury_frames: %d frames with the start effect drawn\n", with_start);
            if (n) {
                fprintf(stderr, "fury_frames: kinds: static %d, morph %d, dynamic %d frames; %d path changes, %d program changes, "
                                "%d cloud changes\n", kind_frames[0], kind_frames[1], kind_frames[2], path_changes, mode_changes,
                        cloud_changes);
                auto line = [](const char* what, const Acc& a) {
                    if (a.n)
                        fprintf(stderr, "fury_frames:   %-16s %5d frames: submit to fence %.3f ms (max %.3f); scene->frame CPU %.2f us (max %.2f)\n",
                                what, a.n, 1e3 * a.t / a.n, 1e3 * a.tmax, 1e6 * a.cpu / a.n, 1e6 * a.cpu_max);
                };
                for (int m = 0; m < 12; m++) {
                    char what[32]; snprintf(what, sizeof what, "mode %d", m);
                    line(what, by_mode[m]);
                }
                line("change frames", at_change);
                line("other frames", steady);
            }
            if (sw_frame > 0 && sw_frame <= frames) {
                fprintf(stderr, "fury_frames: cloud switch at frame %d to %s, %s (%u points): set_clouds %.1f us; frame times (ms):",
                        sw_frame, scene->cloud_name(sa), scene->cloud_name(sb), player->instances(), 1e6 * sw_cpu);
                for (int f = sw_frame - 3; f <= sw_frame + 3; f++)
                    if (f >= 1 && f <= frames) fprintf(stderr, " %d:%.3f", f, 1e3 * times[f - 1]);
                fprintf(stderr, "\n");
            }
            if (fx) {
                auto ms = [&](int k) { return kinds[k] ? 1e3 * busy_kind[k] / kinds[k] : 0.0; };
                fprintf(stderr, "fury_frames: drawn: strips %d (%.3f ms), blend %d (%.3f ms), level quad %d (%.3f ms), "
                                "none %d (%.3f ms); needing a missing alternative %d\n",
                        kinds[FuryFxDraw::kStrips], ms(FuryFxDraw::kStrips), kinds[FuryFxDraw::kBlend], ms(FuryFxDraw::kBlend),
                        kinds[FuryFxDraw::kLevel], ms(FuryFxDraw::kLevel), kinds[FuryFxDraw::kNone], ms(FuryFxDraw::kNone),
                        missing);
            }
            if (n)
                fprintf(stderr, "fury_frames: glow and wave from the logic; frames keeping the last colour %d, pivot %d\n",
                        scene->glow_kept(), scene->pivot_kept());
            if (post_fail) rc = 1;
            vkDestroyFence(gpu.device, fence, nullptr);
        }
        if (trace) fclose(trace);
        if (music) fclose(music);
        if (post) fclose(post);
        if (consts) fclose(consts);
        if (timeline) fclose(timeline);
        if (hash) { fclose(hash); remove(hash_tmp.c_str()); }
    }
    gpu.destroy();
    return rc;
}
