/*
 * ps3recomp - descriptor sets kept by what they hold
 *
 * A backend whose buffer bindings take their offsets at bind time (Vulkan's
 * *_DYNAMIC descriptor types) can draw with a set written earlier whenever
 * the images, samplers, buffer ranges and layout are the same: only the
 * offsets differ from draw to draw. This is the table for that: sets by
 * their full contents, for as long as the pool they came from lives
 * (rsx_set_cache_reset when it restarts). A lookup compares the whole key;
 * the hash only picks the slot. No graphics API in here, so it is tested
 * without a device (tests/test_set_cache.c).
 */
#ifndef PS3RECOMP_RSX_SET_CACHE_H
#define PS3RECOMP_RSX_SET_CACHE_H

#include <stdint.h>
#include <string.h>

#define RSX_SET_CACHE_UNITS 16u
#define RSX_SET_CACHE_SLOTS 2048u            /* a power of two */
#define RSX_SET_CACHE_MAX   1024u            /* entries kept; then lookups miss and nothing is added */

typedef struct {
    uint64_t image[RSX_SET_CACHE_UNITS];     /* view handles */
    uint64_t sampler[RSX_SET_CACHE_UNITS];
    uint64_t buffer[3];                      /* the buffers the offsets apply to */
    uint32_t range[3];                       /* and the range each binding spans */
    uint32_t layout;                         /* which set layout, and anything else that tells sets apart */
} rsx_set_key;

typedef struct {
    rsx_set_key key[RSX_SET_CACHE_SLOTS];
    uint64_t    set[RSX_SET_CACHE_SLOTS];    /* 0 = empty */
    uint32_t    count;
    uint64_t    lookups, hits;
} rsx_set_cache;

static inline void rsx_set_cache_reset(rsx_set_cache* c)
{
    if (!c->count) return;
    memset(c->set, 0, sizeof c->set);
    c->count = 0;
}

/* Keys are compared whole, so fill one from zero (padding included). */
static inline void rsx_set_key_init(rsx_set_key* k) { memset(k, 0, sizeof *k); }

static inline uint32_t rsx_set_key_slot(const rsx_set_key* k)
{
    const uint64_t* w = (const uint64_t*)(const void*)k;
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < sizeof *k / 8u; i++) { h ^= w[i]; h *= 0xFF51AFD7ED558CCDull; h ^= h >> 29; }
    return (uint32_t)h & (RSX_SET_CACHE_SLOTS - 1u);
}

/* The set kept for `k`, or 0. */
static inline uint64_t rsx_set_cache_find(rsx_set_cache* c, const rsx_set_key* k)
{
    c->lookups++;
    for (uint32_t i = rsx_set_key_slot(k), n = 0; n < RSX_SET_CACHE_SLOTS; n++, i = (i + 1u) & (RSX_SET_CACHE_SLOTS - 1u)) {
        if (!c->set[i]) return 0;
        if (!memcmp(&c->key[i], k, sizeof *k)) { c->hits++; return c->set[i]; }
    }
    return 0;
}

/* Keep `set` (non-zero) for `k`, which rsx_set_cache_find did not hold.
 * 0 when the table is full: the set is the caller's alone. */
static inline int rsx_set_cache_add(rsx_set_cache* c, const rsx_set_key* k, uint64_t set)
{
    if (!set || c->count >= RSX_SET_CACHE_MAX) return 0;
    uint32_t i = rsx_set_key_slot(k);
    while (c->set[i]) i = (i + 1u) & (RSX_SET_CACHE_SLOTS - 1u);
    c->key[i] = *k;
    c->set[i] = set;
    c->count++;
    return 1;
}

#endif
