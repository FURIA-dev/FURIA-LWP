/* rsx_caption_msaa.h -- the window caption's antialiasing part (2026-11-24): what the frames
 * of the last caption period were drawn with.
 *   "MSAA 2x", "MSAA 4x", "MSAA 8x"  the host-side forced mode (rsx_draw_engine.c, RSX_ENGINE_FORCE_MSAA;
 *                         not what the console does), shown as soon as it is switched;
 *   "MSAA 2x (game)", "MSAA 4x (game)"  the guest drew targets it declares antialiased
 *                         (SURFACE_FORMAT antialias 3 = 2x1, 4/5 = 2x2) and nothing forced was
 *                         drawn -- with the mode off, or on where its rule never applies;
 *   "MSAA off"            neither.
 * `forced_mode` is the forced count now (0, 2, 4, 8), `forced_drawn` whether a draw was forced in
 * the period, `game_samples` the largest declared grid (sx * sy) drawn in it, 1 or 0 for none.
 * Test: libs/video/tests/test_engine_force_msaa.c (control -DRSX_CAPTION_MSAA_CONTROL). */
#ifndef PS3RECOMP_RSX_CAPTION_MSAA_H
#define PS3RECOMP_RSX_CAPTION_MSAA_H

static inline const char* rsx_caption_msaa(unsigned forced_mode, int forced_drawn, unsigned game_samples)
{
#ifdef RSX_CAPTION_MSAA_CONTROL
    (void)forced_mode; (void)forced_drawn; (void)game_samples;
    return "";
#else
    if (forced_mode > 1u && (forced_drawn || game_samples < 2u))
        return forced_mode >= 8u ? "MSAA 8x" : forced_mode >= 4u ? "MSAA 4x" : "MSAA 2x";
    if (game_samples >= 4u) return "MSAA 4x (game)";
    if (game_samples >= 2u) return "MSAA 2x (game)";
    return "MSAA off";
#endif
}

#endif
