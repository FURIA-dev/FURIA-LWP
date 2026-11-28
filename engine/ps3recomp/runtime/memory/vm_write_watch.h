#pragma once
/* Whether a guest range was written since the caller last asked, from Windows
 * write watch: the host reserves the guest arena with MEM_WRITE_WATCH
 * (vm_init, and hosts that reserve it themselves; PS3RECOMP_WRITE_WATCH=0
 * leaves it out). The hardware dirty bit does the tracking, so writes cost
 * nothing extra. Every write to guest memory is a CPU store through that one
 * mapping (the GPU never writes it), so nothing escapes.
 *
 * Each check is one GetWriteWatch with reset over the range's own pages, so
 * the cost follows the bytes checked, not the arena (a whole-arena refresh
 * took 1-1.7 ms a frame). Reset pages are stamped with a global sequence
 * number, and a caller keeps the number of its last check: two ranges sharing
 * a page cannot hide a write from each other, whichever resets it first.
 * Without write watch (POSIX, or the reservation lacks it) checks answer -1
 * and callers keep their own test. One thread checks. */
#include <stdint.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#endif

typedef struct {
    uint8_t*  base;      /* host address of guest EA 0 */
    uint32_t* stamp;     /* per 4 KB page of the 32-bit guest space */
    void**    buf;
    size_t    buf_n;
    uint32_t  seq;
    int       state;     /* 0 untried, 1 on, -1 off */
} vm_ww;

static inline void vm_ww_off(vm_ww* w)
{
    free(w->stamp); free(w->buf);
    w->stamp = NULL; w->buf = NULL; w->buf_n = 0; w->state = -1;
}

/* 1: a page of [ea, ea + bytes) was written after the check that returned
 * *seq (0 = never checked: always 1); 0: none was; -1: not known. *seq is
 * updated unless the answer is -1. */
static inline int vm_ww_check(vm_ww* w, uint8_t* base, uint32_t ea, uint32_t bytes, uint32_t* seq)
{
#ifdef _WIN32
    if (w->state < 0 || !base || !bytes || (uint64_t)ea + bytes > 0x100000000ull) return -1;
    if (!w->state) {
        w->base = base;
        w->stamp = (uint32_t*)calloc((size_t)1 << 20, sizeof *w->stamp);
        if (!w->stamp) { vm_ww_off(w); return -1; }
        w->state = 1;
    }
    if (base != w->base) return -1;
    const uint32_t p0 = ea >> 12, p1 = (uint32_t)(((uint64_t)ea + bytes - 1u) >> 12);
    const size_t n = (size_t)(p1 - p0) + 1u;
    if (n > w->buf_n) {
        void** b = (void**)realloc(w->buf, n * sizeof *b);
        if (!b) return -1;
        w->buf = b; w->buf_n = n;
    }
    ULONG_PTR count = (ULONG_PTR)n;
    ULONG gran = 0;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, base + ((size_t)p0 << 12), n << 12,
                      w->buf, &count, &gran) != 0 || gran != 4096u) {
        vm_ww_off(w);
        return -1;
    }
    const uint32_t q = ++w->seq;
    for (ULONG_PTR i = 0; i < count; i++)
        w->stamp[(size_t)((uint8_t*)w->buf[i] - base) >> 12] = q;
    int written = *seq == 0;
    for (uint32_t p = p0; p <= p1 && !written; p++)
        written = (int32_t)(w->stamp[p] - *seq) > 0;
    *seq = q;
    return written;
#else
    (void)base; (void)ea; (void)bytes; (void)seq;
    w->state = -1;
    return -1;
#endif
}
