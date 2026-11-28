/* Diagnostic (RSX_ENGINE_FETCH_STATS_STREAMS): which vertex bytes a draw reads
 * are the same bytes at the same address as the last time they were read.
 * A span is cut into 256-byte blocks on absolute addresses, so a draw whose
 * index range moves from frame to frame still meets its blocks again; the
 * partial blocks at a span's ends are counted in bytes only.
 *   fixed    same content, last read in an earlier frame
 *   dup      same content, already read in this frame
 *   changed  the address was read before with other content
 *   fresh    the address was never read
 * tests/test_fetch_stream_stats.c. */
#ifndef RSX_FETCH_STREAM_STATS_H
#define RSX_FETCH_STREAM_STATS_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RSX_FSS_BLOCK 256u
#define RSX_FSS_SLOTS (1u << 20)

typedef struct { uint64_t bytes, blk, fixed, dup, changed, fresh; } rsx_fss_counts;
typedef struct { uint32_t key, frame; uint64_t content; } rsx_fss_entry;
typedef struct { rsx_fss_entry* tab; } rsx_fss;

static inline uint64_t rsx_fss_hash(const uint8_t* p)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < RSX_FSS_BLOCK; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, sizeof w);
        h = (h ^ w) * 1099511628211ull;
    }
    return h ^ h >> 29;
}

/* `src` is the byte at `start`. `frame` only has to differ between frames. */
static inline void rsx_fss_span(rsx_fss* s, uint32_t loc, uint32_t start, const uint8_t* src,
                                uint32_t bytes, uint32_t frame, rsx_fss_counts* c)
{
    if (!s->tab) { s->tab = (rsx_fss_entry*)calloc(RSX_FSS_SLOTS, sizeof *s->tab); if (!s->tab) return; }
    c->bytes += bytes;
    const uint64_t end = (uint64_t)start + bytes;
    for (uint64_t a = ((uint64_t)start + RSX_FSS_BLOCK - 1u) & ~(uint64_t)(RSX_FSS_BLOCK - 1u);
         a + RSX_FSS_BLOCK <= end; a += RSX_FSS_BLOCK) {
        const uint32_t key = ((uint32_t)(a >> 8) | (loc & 1u) << 24) + 1u;
        const uint64_t content = rsx_fss_hash(src + (a - start));
        uint32_t i = (key * 0x9E3779B1u) >> 12, victim = i & (RSX_FSS_SLOTS - 1u);
        rsx_fss_entry* e = NULL;
        for (uint32_t probe = 0; probe < 8u; probe++, i++) {
            rsx_fss_entry* t = &s->tab[i & (RSX_FSS_SLOTS - 1u)];
            if (t->key == key) { e = t; break; }
            if (!t->key) { victim = i & (RSX_FSS_SLOTS - 1u); break; }
            if (frame - t->frame > frame - s->tab[victim].frame) victim = i & (RSX_FSS_SLOTS - 1u);
        }
        c->blk += RSX_FSS_BLOCK;
        if (!e) { e = &s->tab[victim]; e->key = key; c->fresh += RSX_FSS_BLOCK; }
#ifndef FSS_CONTROL   /* the test's control: every block compares equal */
        else if (e->content != content) c->changed += RSX_FSS_BLOCK;
#endif
        else if (e->frame == frame) c->dup += RSX_FSS_BLOCK;
        else c->fixed += RSX_FSS_BLOCK;
        e->content = content; e->frame = frame;
    }
}

#endif
