// fury_logic: prints the particle constants FuryBackdrop computes, one block
// per frame, for comparison with a pinned port run (tools/logic_compare.py).
//   fury_logic <fury.envsettings> <frames> [seed] [--kind static|morph|dynamic|any] [--clouds <dir>]
//       --kind: PickPath's forced kind (default static, as --fury-bg-pin;
//       any: the game's rand() % 3). Other than static needs --clouds, the
//       directory of the 19 .points2 (their bounding boxes).
//   fury_logic <fury.envsettings> --at <static path> <frame>   one frame
//   fury_logic <fury.envsettings> --at morph|dynamic <path> <frame> <cloud> --clouds <dir>
//       one frame of a morph or dynamic path, <cloud> (a .points2 base name,
//       or its index in kFuryCloudNames) the current cloud
//   --height H: the display height the render's levels take (resScale, the
//       sprite size; FuryBackdrop::start), 720 (default) or 1080
//   --host-tanf: static paths' projection through the host's tanf, as before
//       11-26 (FuryBackdrop::set_game_tanf; the default is the game's, which
//       morph and dynamic always use)
// A frame prints the registers its mode's program reads (fury_logic.h); a
// static frame's line is as before, the others' name the kind, mode and clouds.
//   --models <list>: the cloud table from these files or folders (commas
//       between; a folder gives its .points2 recursively, in the model
//       tree's order): every one equally likely (FuryBackdrop::set_models,
//       the wallpaper's), their boxes from their headers, instead of the
//       game's 12 of the 19 in --clouds. Names: the files' base names.
//   --hold <seconds>: the least time a model stays current (FuryBackdrop::
//       set_hold; default 0, the game's)
//   --hold-stats: with <frames>, no per-frame lines: how long each model
//       stayed current (mean, median, p10, p90, min, max) and the paths begun;
//       the morph shots (paths of modes 5, 9, 10, 11): their count, the gaps
//       from one's end to the next one's start (min, mean, max; the first
//       from the run's start apart), the share of time in them, the longest
//       run of other paths, back-to-back repeats of one path, the picks
//       set_morph_wait relaxed or gave up on; the table of every path's
//       duration and mode first
//   --morph-wait <seconds>: the least time between morph shots
//       (FuryBackdrop::set_morph_wait; default 0, the game's)
//   --kinds <mask>: PickPath's kinds allowed (FuryLogicToggles::kinds: 1
//       static, 2 morph, 4 dynamic; default 7), with --kind any
//   fury_logic <fury.envsettings> --picks N [seed] [--kind ...] (--clouds | --models)
//       N path changes at once (FuryBackdrop::change_path, the update's when
//       a clip ends), then per cloud: how often it became the current one
//       at a cloud change, and the changes whose next equals the current
//       (only possible with one model)
//   fury_logic <fury.envsettings> --at-list      "path frame" lines from stdin
//   fury_logic --strips <op> <W> <H>             a strip opcode's draws (tools/fx_strips.py)
//   fury_logic --fx <op> <seed> <W> <H>          a blend or quad opcode's draw (tools/fx_quads.py)
// Each frame's line ends with the sub-effect opcode (hex), its seed and the
// draws it adds (tools/fx_counts.py).
// Verification options for <frames> runs, applied after start, before the
// first frame (defaults: none):
//   --skip-rands N     N rand() calls skipped
//   --clip-frame N     the first path's clip put at frame N
//   --clock-frames N   the sub-effect clock run N frames ahead, the next script due at once
//   --bands <file>     the sound system's bands per frame from a file
//                      (FuryBandFile): a FURYEQB1 table as the menu theme (frame
//                      f's sound update at t = f/60, dt 1/60), or an
//                      eq_record.py frames.bin (frame f: record f's s+0x24);
//                      without it, the pin. Adds per frame a line
//                      "eq <f> pulse <bits> bands <16 x bits> peaks <16 x bits>":
//                      musicPulse and the widget's +0x194 and +0x1D4.
//   fury_logic --audio <raw f32 stereo> <rate> <out> <frames, 0 all>  the PC
//                      audio path (music.h) on a decoded file, per 60 fps frame
//                      (tools/eq_audio.py stats).
//   fury_logic --audio-blocks <raw f32 stereo 48 kHz> <out>  every analyser
//                      block (tools/eq_audio.py native, check --aud).
//   fury_logic --eq-units <table B> <seq> <out>  the music's pieces on a
//                      recording's sequence (tools/eq_native.py writes <seq>
//                      and compares <out>): per row the normaliser chained on
//                      the row's recorded block (replay C) and on the table's
//                      block at the row's t (replay B), the peak update from
//                      the row's recorded previous peaks and widget bands, and
//                      musicPulse from those bands.
//   fury_logic --post-units <in> <out>  the glow (m, draw 3's colour) and
//                      the wave (draw 4's pivot and vertices) on recorded
//                      inputs (tools/post_check_rpcs3.py; the formats at the
//                      code).
// These three are fitted to the port's boot (113 rand calls, clip frame 250,
// clock >= 100 frames), not derived. With them, against the port run
// baseline_20261102/menu_1.csv, 7188 of 7188 frames agree:
//   fury_logic fury.envsettings 7200 --skip-rands 113 --clip-frame 250 --clock-frames 250 > fx.txt
//   python tools/fx_counts.py .../menu_1.csv fx.txt 10 --offset 435
#include "fury_logic.h"
#include "fury_models.h"
#include "music.h"

#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <chrono>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static float F_bits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

int main(int argc, char** argv)
{
    // fury_logic --write-env <fury.envsettings> <out>: the parsed FuryEnv as
    // the derived file (FuryEnv::save; tools/make_data.py, data/fury.env),
    // read back and compared byte for byte with the parse: "SAME" (exit 0).
    if (argc == 4 && !strcmp(argv[1], "--write-env")) {
        FuryEnv a, b;
        std::string err;
        if (!a.load(argv[2], err) || !a.save(argv[3], err) || !b.load(argv[3], err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
        const bool same = !memcmp(&a, &b, sizeof a);
        printf("%s: %zu bytes of FuryEnv, %s\n", argv[3], sizeof a, same ? "SAME as the parse" : "DIFFERENT from the parse");
        return same ? 0 : 1;
    }
    if (argc == 5 && !strcmp(argv[1], "--strips")) {
        const int op = (int)strtol(argv[2], nullptr, 0);
        std::vector<FuryStrip> s(fury_fx_strips(op, 0, 0, nullptr, 0));
        fury_fx_strips(op, atoi(argv[3]), atoi(argv[4]), s.data(), (int)s.size());
        for (size_t i = 0; i < s.size(); i++) {
            uint32_t u[16]; memcpy(u, s[i].v, sizeof u);
            printf("strip %zu viewport %d %d %d %d", i, s[i].x, s[i].y, s[i].w, s[i].h);
            for (uint32_t w : u) printf(" %08x", w);
            printf("\n");
        }
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "--fx")) {
        const int op = (int)strtol(argv[2], nullptr, 0);
        const int32_t seed = (int32_t)strtoul(argv[3], nullptr, 0);
        const FuryFxDraw d = fury_fx_draw(op, seed, atoi(argv[4]), atoi(argv[5]));
        static const char* const kind[] = { "none", "blend", "level", "clear", "strips" };
        uint32_t a; memcpy(&a, &d.alpha, 4);
        printf("op %02x seed %08x kind %s alpha %08x level %d viewport %d %d %d %d seed_after %08x\n", op,
               (uint32_t)seed, kind[d.kind], a, d.level, d.x, d.y, d.w, d.h, (uint32_t)d.seed_after);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--audio-blocks")) {
        // Every block of the analyser (music.h FuryAnalyser) on <in>, raw f32
        // stereo at 48 kHz, fed 800 frames at a time. <out>: "FURYAUB1",
        // u32 blocks, then 16 f32 per block (block j covers samples
        // 512 (j - 1) .. 512 (j + 1), zeros before 0).
        FILE* in = fopen(argv[2], "rb");
        if (!in) { fprintf(stderr, "cannot open %s\n", argv[2]); return 1; }
        std::vector<float> x;
        float buf[4096];
        size_t got;
        while ((got = fread(buf, 4, 4096, in)) > 0) x.insert(x.end(), buf, buf + got);
        fclose(in);
        FILE* out = fopen(argv[3], "wb");
        if (!out) { fprintf(stderr, "cannot write %s\n", argv[3]); return 1; }
        uint32_t nb = 0;
        fwrite("FURYAUB1", 8, 1, out);
        fwrite(&nb, 4, 1, out);
        FuryAnalyser an;
        const size_t frames = x.size() / 2;
        for (size_t pos = 0; pos < frames; pos++)
            if (an.feed(&x[2 * pos], 1)) { fwrite(an.block(), 4, 16, out); nb++; }
        fseek(out, 8, SEEK_SET);
        fwrite(&nb, 4, 1, out);
        fclose(out);
        fprintf(stderr, "fury_logic --audio-blocks: %u blocks\n", nb);
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "--audio")) {
        // The PC audio path (music.h FuryPcMusic) offline: <in> raw f32
        // stereo at <rate> Hz, fed 1/60 s per frame (rate / 60 frames, the
        // remainder carried), the sound update with dt 1/60 after each feed.
        // <out>: "FURYAUD1", u32 frames, u32 blocks, then per frame u32 blocks
        // so far, 16 f32 last block (the records' +0), 16 f32 bands (s+0x24).
        const unsigned rate = (unsigned)atoi(argv[3]);
        FILE* in = fopen(argv[2], "rb");
        if (!in || !rate) { fprintf(stderr, "cannot open %s\n", argv[2]); return 1; }
        std::vector<float> x;
        float buf[4096];
        size_t got;
        while ((got = fread(buf, 4, 4096, in)) > 0) x.insert(x.end(), buf, buf + got);
        fclose(in);
        const size_t frames = x.size() / 2;
        FILE* out = fopen(argv[4], "wb");
        if (!out) { fprintf(stderr, "cannot write %s\n", argv[4]); return 1; }
        const int limit = atoi(argv[5]);
        FuryPcMusic pc;
        pc.reset();
        uint32_t nf = 0, nb = 0;
        fwrite("FURYAUD1", 8, 1, out);
        fwrite(&nf, 4, 1, out);
        fwrite(&nb, 4, 1, out);
        size_t pos = 0, acc = 0;
        while (pos < frames && (limit <= 0 || (int)nf < limit)) {
            acc += rate;
            size_t n = acc / 60;
            acc %= 60;
            if (n > frames - pos) n = frames - pos;
            pc.push(&x[2 * pos], n, 2, rate);
            pos += n;
            float bands[16];
            pc.bands(F_bits(0x3c888889), bands);   // 1/60
            const uint32_t b = (uint32_t)pc.analyser().blocks();
            fwrite(&b, 4, 1, out);
            fwrite(pc.analyser().block(), 4, 16, out);
            fwrite(bands, 4, 16, out);
            nf++;
        }
        nb = (uint32_t)pc.analyser().blocks();
        fseek(out, 8, SEEK_SET);
        fwrite(&nf, 4, 1, out);
        fwrite(&nb, 4, 1, out);
        fclose(out);
        fprintf(stderr, "fury_logic --audio: %u frames, %u blocks\n", nf, nb);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "--eq-units")) {
        // <seq>: "FURYEQS1", u32 rows, u32 flags, 16 f32 floors, 16 f32 peaks
        // (the normaliser's state before row 0), then rows of f64 t, f32 dt,
        // 16 f32 recorded block, 16 f32 widget bands, 16 f32 previous peaks.
        // <out>: "FURYEQO1", u32 rows, then rows of 16 f32 replay C, 16 f32
        // replay B, 16 f32 peaks, f32 pulse. Little-endian throughout.
        FuryMenuTheme theme;
        std::string err;
        if (!theme.load(argv[2], err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
        FILE* in = fopen(argv[3], "rb");
        if (!in) { fprintf(stderr, "cannot open %s\n", argv[3]); return 1; }
        char magic[8];
        uint32_t rows = 0, flags = 0;
        float fl0[16], pk0[16];
        if (fread(magic, 8, 1, in) != 1 || memcmp(magic, "FURYEQS1", 8) || fread(&rows, 4, 1, in) != 1 ||
            fread(&flags, 4, 1, in) != 1 || fread(fl0, 4, 16, in) != 16 || fread(pk0, 4, 16, in) != 16) {
            fprintf(stderr, "%s: not a FURYEQS1 sequence\n", argv[3]);
            return 1;
        }
        FILE* out = fopen(argv[4], "wb");
        if (!out) { fprintf(stderr, "cannot write %s\n", argv[4]); return 1; }
        fwrite("FURYEQO1", 8, 1, out);
        fwrite(&rows, 4, 1, out);
        FuryBandNormaliser c;
        c.set_state(fl0, pk0);
        theme.normaliser().set_state(fl0, pk0);
        uint32_t done = 0;
        for (; done < rows; done++) {
            double t;
            float dt, raw[16], wb[16], wp[16], o[49];
            if (fread(&t, 8, 1, in) != 1 || fread(&dt, 4, 1, in) != 1 || fread(raw, 4, 16, in) != 16 ||
                fread(wb, 4, 16, in) != 16 || fread(wp, 4, 16, in) != 16)
                break;
            c.step(raw, dt, o);
            theme.bands(t, dt, o + 16);
            memcpy(o + 32, wp, sizeof wp);
            fury_peak_update(o + 32, wb, F_bits(kFuryPeakDamp));
            o[48] = fury_music_pulse(wb + 10, 0.6f, 1.2f);
            fwrite(o, 4, 49, out);
        }
        fclose(in);
        fclose(out);
        fprintf(stderr, "fury_logic --eq-units: %u of %u rows\n", done, rows);
        return done == rows ? 0 : 1;
    }
    if (argc == 4 && !strcmp(argv[1], "--post-units")) {
        // The glow and the wave on recorded inputs (tools/post_check_rpcs3.py
        // writes <in>, compares <out>). <in>: "FURYPSI1", u32 rows, then rows
        // of 16 f32 peaks (widget +0x1D4), f32 m_prev (g+0x1770 before the
        // render), f32 m (g+0x1770 after it), 16 f32 view, 16 f32 projection
        // (columns), 6 f32 box (min, max). <out>: "FURYPSO1", u32 rows, then
        // rows of f32 m of the peaks (fury_glow_mean), u32 colour (of the
        // row's m and m_prev), u32 pivot given (0 at w == 0), 2 f32 pivot,
        // 128 f32 draw 4's vertices. Little-endian.
        FILE* in = fopen(argv[2], "rb");
        if (!in) { fprintf(stderr, "cannot open %s\n", argv[2]); return 1; }
        char magic[8];
        uint32_t rows = 0;
        if (fread(magic, 8, 1, in) != 1 || memcmp(magic, "FURYPSI1", 8) || fread(&rows, 4, 1, in) != 1) {
            fprintf(stderr, "%s: not a FURYPSI1 file\n", argv[2]);
            return 1;
        }
        FILE* out = fopen(argv[3], "wb");
        if (!out) { fprintf(stderr, "cannot write %s\n", argv[3]); return 1; }
        fwrite("FURYPSO1", 8, 1, out);
        fwrite(&rows, 4, 1, out);
        uint32_t done = 0;
        for (; done < rows; done++) {
            float r[16 + 2 + 16 + 16 + 6];
            if (fread(r, 4, sizeof r / 4, in) != sizeof r / 4) break;
            float view[4][4], proj[4][4];
            memcpy(view, r + 18, sizeof view);
            memcpy(proj, r + 34, sizeof proj);
            FuryCloudBox box;
            for (int i = 0; i < 3; i++) { box.min[i] = r[50 + i]; box.max[i] = r[53 + i]; }
            box.valid = true;
            const float m = fury_glow_mean(r);
            const uint32_t colour = fury_glow_color(r[17], r[16]);
            float pivot[2] = { 0, 0 }, v[16][8] = {};
            const uint32_t ok = fury_wave_pivot(view, proj, box, r, pivot) ? 1 : 0;
            if (ok) fury_wave_vertices(pivot, v);
            fwrite(&m, 4, 1, out); fwrite(&colour, 4, 1, out); fwrite(&ok, 4, 1, out);
            fwrite(pivot, 4, 2, out); fwrite(v, 4, 128, out);
        }
        fclose(in);
        fclose(out);
        fprintf(stderr, "fury_logic --post-units: %u of %u rows\n", done, rows);
        return done == rows ? 0 : 1;
    }
    if (argc == 4 && !strcmp(argv[1], "--band-units")) {
        // The band (fury_band) and the game clock (FuryGameClock) on recorded
        // timer values (tools/band_check_rpcs3.py writes <in>, compares <out>).
        // <in>: "FURYBDI1", u32 rows, then rows of f64 T, f64 T_prev. <out>:
        // "FURYBDO1", u32 rows, then rows of 3 f32 y, 3 f32 v (fury_band(T)),
        // f32 the main loop's frame dt from T_prev to T (FuryGameClock::
        // advance_to: frsp(T - T_prev), floored at 0, capped at 1/30, as
        // 0x11C78..0x11CB0). Little-endian.
        FILE* in = fopen(argv[2], "rb");
        if (!in) { fprintf(stderr, "cannot open %s\n", argv[2]); return 1; }
        char magic[8];
        uint32_t rows = 0;
        if (fread(magic, 8, 1, in) != 1 || memcmp(magic, "FURYBDI1", 8) || fread(&rows, 4, 1, in) != 1) {
            fprintf(stderr, "%s: not a FURYBDI1 file\n", argv[2]);
            return 1;
        }
        FILE* out = fopen(argv[3], "wb");
        if (!out) { fprintf(stderr, "cannot write %s\n", argv[3]); return 1; }
        fwrite("FURYBDO1", 8, 1, out);
        fwrite(&rows, 4, 1, out);
        uint32_t done = 0;
        for (; done < rows; done++) {
            double tt[2];
            if (fread(tt, 8, 2, in) != 2) break;
            float o[7];
            fury_band(tt[0], o, o + 3);
            FuryGameClock c;
            c.set_t(tt[1]);
            c.advance_to(tt[0]);
            o[6] = c.frame_dt();
            fwrite(o, 4, 7, out);
        }
        fclose(in);
        fclose(out);
        fprintf(stderr, "fury_logic --band-units: %u of %u rows\n", done, rows);
        return done == rows ? 0 : 1;
    }
    // The start-state options, taken out of the argument list wherever they are.
    int skip_rands = 0, clip_frame = -1, clock_frames = 0, height = 720, m = 1;
    const char *kind_opt = "static", *clouds_dir = nullptr, *bands_path = nullptr;
    int models_at = 0, picks = 0;
    float hold = 0.0f, morph_wait = 0.0f;
    int kinds_mask = 7;
    bool hold_stats = false;
    bool game_tanf = true, start_fx = true;
    for (int i = 1; i < argc; i++) {
        int* opt = !strcmp(argv[i], "--skip-rands") ? &skip_rands : !strcmp(argv[i], "--clip-frame") ? &clip_frame
                 : !strcmp(argv[i], "--clock-frames") ? &clock_frames : !strcmp(argv[i], "--height") ? &height : nullptr;
        const char** sopt = !strcmp(argv[i], "--kind") ? &kind_opt : !strcmp(argv[i], "--clouds") ? &clouds_dir
                          : !strcmp(argv[i], "--bands") ? &bands_path : nullptr;
        if (!strcmp(argv[i], "--game-tanf")) game_tanf = true;
        else if (!strcmp(argv[i], "--host-tanf")) game_tanf = false;
        else if (!strcmp(argv[i], "--no-start-fx")) start_fx = false;
        else if (!strcmp(argv[i], "--models") && i + 1 < argc) models_at = ++i;
        else if (!strcmp(argv[i], "--picks") && i + 1 < argc) picks = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--hold") && i + 1 < argc) hold = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--hold-stats")) hold_stats = true;
        else if (!strcmp(argv[i], "--morph-wait") && i + 1 < argc) morph_wait = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--kinds") && i + 1 < argc) kinds_mask = atoi(argv[++i]);
        else if (opt && i + 1 < argc) *opt = atoi(argv[++i]);
        else if (sopt && i + 1 < argc) *sopt = argv[++i];
        else argv[m++] = argv[i];
    }
    argc = m;
    if (argc < 2 || (argc < 3 && !picks)) {
        fprintf(stderr, "usage: fury_logic <fury.envsettings> <frames> [seed] [--kind static|morph|dynamic|any] [--clouds <dir>]\n"
                        "                  [--skip-rands N] [--clip-frame N] [--clock-frames N] [--height H]\n"
                        "       fury_logic <fury.envsettings> --at [morph|dynamic] <path> <frame> [<cloud>] [--clouds <dir>]\n");
        return 2;
    }
    FuryEnv env;
    std::string err;
    if (!env.load(argv[1], err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    static FuryCloudBox boxes[19];
    if (clouds_dir && !fury_load_cloud_boxes(clouds_dir, boxes, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    // The clouds' names (kFuryCloudNames, or --models'), and --models' boxes.
    std::vector<std::string> names(kFuryCloudNames, kFuryCloudNames + 19);
    std::vector<FuryCloudBox> mboxes;
    if (models_at) {
        int wn = 0;
        wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &wn);
        const std::wstring list = w && models_at < wn ? w[models_at] : L"";
        if (w) LocalFree(w);
        std::vector<std::wstring> files;
        std::vector<std::string> labels;
        size_t at = 0;
        while (at <= list.size()) {
            const size_t c = list.find(L',', at);
            const std::wstring item = list.substr(at, c == std::wstring::npos ? std::wstring::npos : c - at);
            if (!item.empty()) {
                const std::vector<std::wstring> f = fury_models_expand(item, &labels);
                files.insert(files.end(), f.begin(), f.end());
            }
            if (c == std::wstring::npos) break;
            at = c + 1;
        }
        names.clear();
        for (size_t i = 0; i < files.size(); i++) {
            FuryCloudBox bx;
            uint32_t count, data;
            std::string why;
            if (!fury_read_cloud_header(files[i], bx, count, data, why)) { fprintf(stderr, "fury_logic: --models: %s left out: %s\n", labels[i].c_str(), why.c_str()); continue; }
            mboxes.push_back(bx);
            names.push_back(labels[i]);
        }
        if (mboxes.empty()) { fprintf(stderr, "fury_logic: --models: no model\n"); return 2; }
        fprintf(stderr, "fury_logic: --models: %zu models\n", mboxes.size());
    }
    auto name_of = [&](int i) { return i >= 0 && i < (int)names.size() ? names[i].c_str() : "?"; };
    // --at [kind] <path> <frame> [<cloud>]: the kind word is optional (static)
    const bool at = !picks && argc > 4 && !strcmp(argv[2], "--at"), list = !picks && argc > 2 && !strcmp(argv[2], "--at-list");
    int at_kind = FuryBackdrop::kStatic, at_arg = 3, at_cloud = 0;
    if (at && (!strcmp(argv[3], "morph") || !strcmp(argv[3], "dynamic"))) {
        at_kind = !strcmp(argv[3], "morph") ? FuryBackdrop::kMorph : FuryBackdrop::kDynamic;
        at_arg = 4;
        if (argc < 7) { fprintf(stderr, "--at %s needs <path> <frame> <cloud>\n", argv[3]); return 2; }
        at_cloud = -1;
        for (int i = 0; i < (int)names.size(); i++) if (names[i] == argv[6]) at_cloud = i;
        if (at_cloud < 0 && argv[6][0] >= '0' && argv[6][0] <= '9') at_cloud = atoi(argv[6]);
        if (at_cloud < 0 || at_cloud >= (int)names.size()) { fprintf(stderr, "unknown cloud %s\n", argv[6]); return 2; }
    }
    const int force = !strcmp(kind_opt, "any") ? 0 : !strcmp(kind_opt, "morph") ? 1 : !strcmp(kind_opt, "dynamic") ? 2 : 3;
    if ((force != 3 || at_kind != FuryBackdrop::kStatic || picks) && !clouds_dir && !models_at) {
        fprintf(stderr, "morph and dynamic paths need --clouds <dir of the 19 .points2>\n");
        return 2;
    }
    const int n = at ? 1 : list ? 1 << 30 : picks ? 0 : atoi(argv[2]);
    const uint32_t seed = picks ? (argc > 2 ? (uint32_t)strtoul(argv[2], nullptr, 0) : FuryBackdrop::kPortSeed)
                        : argc > 3 && !at ? (uint32_t)strtoul(argv[3], nullptr, 0) : FuryBackdrop::kPortSeed;
    FuryBandFile band_file;
    if (bands_path && !band_file.load(bands_path, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    FuryBackdrop b;
    b.force_kind(force);
    b.set_game_tanf(game_tanf);
    b.set_start_fx(start_fx);
    if (models_at) { b.set_clouds(mboxes.data(), (int)mboxes.size()); b.set_models((int)mboxes.size()); }
    else if (clouds_dir) b.set_clouds(boxes);
    b.set_hold(hold);
    b.set_morph_wait(morph_wait);
    if (kinds_mask != 7) { FuryLogicToggles t; t.kinds = kinds_mask; b.set_toggles(t); }
    b.start(env, seed, height);
    if (hold_stats && !at && !list && !picks) {
        // Every path's duration and mode, as PickPath takes them.
        static const char* const kn[] = { "static", "morph", "dynamic" };
        for (int k = 0; k < 3; k++)
            for (int i = 0; i <= (k == 2 ? 3 : 7); i++)
                printf("path %-7s %d: %8.3f s, mode %2d%s\n", kn[k], i, b.path_duration(k, i), b.path_mode(k, i),
                       FuryBackdrop::needs_new_cloud(b.path_mode(k, i)) ? " (morph shot)" : "");
        // How long each model stays current (the time between changes of
        // +0x244), over <frames> steps at 1/60; the first and the last stay
        // (cut by the run's ends) left out.
        std::vector<double> stays;
        long long last = -1;
        int cur = b.cloud(), changes = 0, kinds[3] = {}, to_itself = 0;
        long long frames_paths = 0, paths = 0;
        int last_path = -1, last_kind = -1;
        // The morph shots: a path begins on the frame its clip is at 1 (the
        // step that picked it); a morph shot ends on the frame the next path
        // begins. Gaps in frames (dt 1/60), and in the logic's own clock
        // (start: hold_clock() - morph_end() as the pick sees it).
        long long morphs = 0, morph_frames = 0, run = 0, longest_run = 0, repeats = 0, first_morph = -1;
        long long end_frame = -1, gap_min = -1, gap_max = 0, gap_n = 0;
        double gap_sum = 0, clock_gap_min = -1;
        bool in_morph = false;
        int prev_id = -1;
        for (int f = 0; f < n; f++) {
            if (bands_path) { float bands[16]; band_file.bands(f, f / 60.0, 1.0f / 60.0f, bands); b.set_bands(bands); }
            b.step();
            if (b.kind() != last_kind || b.path() != last_path || b.frame() == 1) {
                if (b.frame() == 1) { paths++; kinds[b.kind()]++; if (b.mode() == 5 || b.mode() == 9 || b.mode() == 10 || b.mode() == 11) to_itself += b.cloud() == b.next_cloud(); }
                last_kind = b.kind(); last_path = b.path();
            }
            if (b.frame() == 1) {
                const int id = b.kind() * 8 + b.path();
                repeats += id == prev_id;
                prev_id = id;
                if (in_morph) end_frame = f;   // the morph shot before ended here
                in_morph = FuryBackdrop::needs_new_cloud(b.mode());
                if (in_morph) {
                    morphs++;
                    if (first_morph < 0) first_morph = f;
                    if (end_frame >= 0) {
                        const long long g = f - end_frame;
                        gap_min = gap_min < 0 || g < gap_min ? g : gap_min;
                        gap_max = g > gap_max ? g : gap_max;
                        gap_sum += g; gap_n++;
                        // the pick's own measure: the clock at this pick minus the
                        // last end (this step's, if it ended one)
                        const double cg = b.hold_clock() - b.morph_end();
                        clock_gap_min = clock_gap_min < 0 || cg < clock_gap_min ? cg : clock_gap_min;
                    }
                    run = 0;
                } else if (++run > longest_run) longest_run = run;
            }
            morph_frames += in_morph;
            frames_paths++;
            if (b.cloud() != cur) {
                if (last >= 0) stays.push_back((f - last) / 60.0);
                last = f; cur = b.cloud(); changes++;
            }
        }
        printf("morph wait %.3f s: %lld morph shots; first begins at %.3f s; gaps end to start (s): min %.3f, mean %.3f, max %.3f (%lld gaps; clock min %.6f); "
               "%.2f%% of the time in morph shots; longest run of other paths %lld; back-to-back repeats %lld; picks relaxed %d, given up %d\n",
               morph_wait, morphs, first_morph / 60.0, gap_min / 60.0, gap_n ? gap_sum / gap_n / 60.0 : 0.0, gap_max / 60.0, gap_n,
               clock_gap_min, n ? 100.0 * morph_frames / n : 0.0, longest_run, repeats, b.wait_relaxed(), b.wait_gave_up());
        std::sort(stays.begin(), stays.end());
        double sum = 0;
        for (double s : stays) sum += s;
        auto q = [&](double p) { return stays.empty() ? 0.0 : stays[(size_t)(p * (stays.size() - 1) + 0.5)]; };
        printf("hold %.3f s, %d frames (%.1f h at 60 fps), %d models: %d model changes, %zu whole stays\n", hold, n, n / 216000.0,
               (int)names.size(), changes, stays.size());
        if (!stays.empty())
            printf("time as current (s): mean %.2f, median %.2f, p10 %.2f, p90 %.2f, min %.2f, max %.2f\n", sum / stays.size(), q(0.5),
                   q(0.1), q(0.9), stays.front(), stays.back());
        printf("paths begun: %lld (static %d, morph %d, dynamic %d); transitions from a model to itself %d; mean path %.2f s\n", paths,
               kinds[0], kinds[1], kinds[2], to_itself, paths ? frames_paths / 60.0 / paths : 0.0);
        return 0;
    }
    if (picks) {
        // The table's draws over N path changes (the wallpaper's: set_models).
        const int nc = (int)names.size();
        std::vector<long long> became(nc), next_drawn(nc);
        long long changes = 0, to_itself = 0;
        int cur = b.cloud(), nxt = b.next_cloud();
        printf("start: cloud %s next %s\n", name_of(cur), name_of(nxt));
        const auto t0 = std::chrono::steady_clock::now();
        for (int k = 0; k < picks; k++) {
            b.change_path();
            if (b.cloud() != cur || b.next_cloud() != nxt) {
                changes++;
                if (b.cloud() >= 0 && b.cloud() < nc) became[b.cloud()]++;
                if (b.next_cloud() >= 0 && b.next_cloud() < nc) next_drawn[b.next_cloud()]++;
            } else if (b.mode() == 5 || b.mode() == 9 || b.mode() == 10 || b.mode() == 11) {
                // a cloud change that changed nothing: one model, to itself
            }
            if (b.next_cloud() == b.cloud()) to_itself++;
            cur = b.cloud(); nxt = b.next_cloud();
        }
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        long long lo = -1, hi = 0;
        for (int i = 0; i < nc; i++) { lo = lo < 0 || next_drawn[i] < lo ? next_drawn[i] : lo; hi = next_drawn[i] > hi ? next_drawn[i] : hi; }
        printf("%d path changes in %.3f s, %lld cloud changes, %lld with next == current; %d models\n", picks, sec, changes,
               to_itself, nc);
        for (int i = 0; i < nc; i++)
            printf("  %-32s became current %8lld  drawn as next %8lld  (%.4f of the draws)\n", name_of(i), became[i], next_drawn[i],
                   changes ? (double)next_drawn[i] / (double)changes : 0.0);
        printf("drawn as next: min %lld max %lld, expected %.1f each\n", lo, hi, nc ? (double)changes / nc : 0.0);
        return 0;
    }
    if (!at && !list) fprintf(stderr, "fury_logic: OnEnable's start effect: script %d\n", b.start_fx_script());
    if (skip_rands || clip_frame >= 0 || clock_frames) b.set_start_state(skip_rands, clip_frame, clock_frames);
    static float c[512][4];
    static const char* const kinds[] = { "static", "morph", "dynamic" };
    for (int f = 0; f < n; f++) {
        int path, frame;
        if (at && at_kind == FuryBackdrop::kStatic) b.jump(atoi(argv[3]), atoi(argv[4]));
        else if (at) b.jump(at_kind, atoi(argv[at_arg]), atoi(argv[at_arg + 1]), at_cloud);
        else if (list) { if (scanf("%d %d", &path, &frame) != 2) break; b.jump(path, frame); }
        else {
            if (bands_path) {
                float bands[16];
                band_file.bands(f, f / 60.0, 1.0f / 60.0f, bands);
                b.set_bands(bands);
            }
            b.step();
        }
        b.particle_constants(c);
        // OnEnable's start effect, on the frames its slot steps: " start <op>
        // seed <seed> draws <n>" after the line (the line as before otherwise)
        char st[64] = "";
        if (b.start_fx_draws())
            snprintf(st, sizeof st, " start %02x seed %08x draws %d", b.start_fx_op(), (uint32_t)b.start_fx_seed(),
                     b.start_fx_draws());
        if (b.kind() == FuryBackdrop::kStatic)   // the static line as before (tools/logic_compare.py, fx_counts.py)
            printf("frame %d path %d at %d/%d fx %02x seed %08x draws %d%s\n", f, b.path(), b.frame(), b.frames(),
                   b.fx_op(), (uint32_t)b.fx_seed(), b.fx_draws(), st);
        else
            printf("frame %d path %d %s mode %d cloud %s next %s at %d/%d fx %02x seed %08x draws %d%s\n", f, b.path(),
                   kinds[b.kind()], b.mode(), name_of(b.cloud()), name_of(b.next_cloud()), b.frame(),
                   b.frames(), b.fx_op(), (uint32_t)b.fx_seed(), b.fx_draws(), st);
        if (bands_path) {
            auto bits = [](float x) { uint32_t u; memcpy(&u, &x, 4); return u; };
            printf("eq %d pulse %08x bands", f, bits(b.music_pulse()));
            for (int i = 0; i < 16; i++) printf(" %08x", bits(b.widget_bands()[i]));
            printf(" peaks");
            for (int i = 0; i < 16; i++) printf(" %08x", bits(b.widget_peaks()[i]));
            printf("\n");
        }
        int regs[32];
        const int nr = b.constant_registers(regs);
        for (int i = 0; i < nr; i++) {
            const int r = regs[i];
            uint32_t u[4]; memcpy(u, c[r], 16);
            printf("c[%d] %08x %08x %08x %08x  %g %g %g %g\n", r, u[0], u[1], u[2], u[3], c[r][0], c[r][1], c[r][2], c[r][3]);
        }
    }
    return 0;
}
