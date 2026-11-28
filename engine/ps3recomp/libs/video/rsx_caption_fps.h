/* rsx_caption_fps.h -- the window caption's FPS, counted as RPCS3 does:
 * presented frames over the elapsed time, refreshed every 0.5 s, timed with
 * a microsecond clock (a millisecond tick clock is ~15.6 ms coarse on
 * Windows, ~1.5% of a one-second window). */
#ifndef PS3RECOMP_RSX_CAPTION_FPS_H
#define PS3RECOMP_RSX_CAPTION_FPS_H

#define RSX_CAPTION_FPS_PERIOD_US 500000ull

typedef struct {
    unsigned long long start_us;   /* 0 until the first tick */
    unsigned           start_frames;
    double             fps;
} rsx_caption_fps;

/* Returns 1 when `fps` was refreshed (and the caption should be redrawn). */
static inline int rsx_caption_fps_tick(rsx_caption_fps* c, unsigned long long now_us,
                                       unsigned frames)
{
    if (!c->start_us) { c->start_us = now_us; c->start_frames = frames; return 0; }
    const unsigned long long dt = now_us - c->start_us;
    if (dt < RSX_CAPTION_FPS_PERIOD_US) return 0;
    c->fps = (double)(unsigned)(frames - c->start_frames) * 1e6 / (double)dt;
    c->start_us = now_us;
    c->start_frames = frames;
    return 1;
}

#endif
