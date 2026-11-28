/*
 * rsx_window_fit.h -- the window's first client size, kept on the screen.
 *
 * A backend opens its window at the guest's display size scaled to the screen's DPI. A
 * 1920x1080 display buffer at 125% is a 2400x1350 client, larger than a 1920x1080 screen:
 * the window then opens partly off screen. rsx_window_fit shrinks such a size, aspect kept,
 * to the largest that fits the room left (the work area less the window frame); a size that
 * fits is returned unchanged. Only the window shrinks: the display image keeps the guest's
 * size and the present scales it to the client.
 *
 * Test: tests/test_rsx_window_fit.c (control -DRSX_WINDOW_FIT_CONTROL, the size unchanged).
 */
#ifndef RSX_WINDOW_FIT_H
#define RSX_WINDOW_FIT_H

static inline void rsx_window_fit(int* w, int* h, int room_w, int room_h)
{
#ifndef RSX_WINDOW_FIT_CONTROL
    if (*w <= 0 || *h <= 0 || room_w <= 0 || room_h <= 0) return;
    if (*w <= room_w && *h <= room_h) return;
    /* The tighter of the two ratios, in integers: w * room_h against h * room_w. */
    if ((long long)*w * room_h >= (long long)*h * room_w) {
        *h = (int)((long long)*h * room_w / *w);
        *w = room_w;
    } else {
        *w = (int)((long long)*w * room_h / *h);
        *h = room_h;
    }
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
#else
    (void)w; (void)h; (void)room_w; (void)room_h;
#endif
}

#endif /* RSX_WINDOW_FIT_H */
