/*
 * ps3recomp - the identity of a host sampler made from guest texture state
 *
 * A backend that keeps one host sampler per distinct state looks it up by
 * these keys: rsx_sampler_key_of for the draw engine's rsx_be_sampler_desc
 * (rsx_vulkan_backend.c, vk_eng_sampler), rsx_sampler_key_regs for a unit's
 * raw registers (vk_unit_sampler, the vtable path). Two units that differ in
 * any field a sampler is built from must not share one; here, in particular,
 * the LOD bias (SET_TEXTURE_FILTER [12:0]), which is exact in both keys.
 *
 * The min/max LOD half of rsx_sampler_key_of keeps the layout vk_eng_sampler
 * always had: each float's top 16 bits (sign, exponent, 7 fraction bits).
 *
 * RSX_LOD_BIAS_KEY_CONTROL leaves the bias out of both keys (two units that
 * differ only in bias share a sampler): test_engine_lod_bias.c's control.
 */
#ifndef RSX_SAMPLER_KEY_H
#define RSX_SAMPLER_KEY_H

#include "rsx_draw_engine.h"
#include <string.h>

typedef struct { u64 lo; u32 bias; } rsx_sampler_key;

/* A float's bits, +0 for either zero (a -0 bias samples as +0 does). */
static inline u32 rsx_sampler_float_bits(float f)
{
    u32 u;
    if (f == 0.0f) return 0u;
    memcpy(&u, &f, 4);
    return u;
}

static inline rsx_sampler_key rsx_sampler_key_of(const rsx_be_sampler_desc* d)
{
    u32 lo, hi;
    memcpy(&lo, &d->min_lod, 4); memcpy(&hi, &d->max_lod, 4);
    rsx_sampler_key k;
    k.lo = (u64)d->min_linear | ((u64)d->mag_linear << 1) | ((u64)d->mip_linear << 2)
         | ((u64)d->mip_present << 3) | ((u64)(d->wrap_s & 0xF) << 4)
         | ((u64)(d->wrap_t & 0xF) << 8) | ((u64)(d->wrap_r & 0xF) << 12)
         | ((u64)(lo >> 16) << 16) | ((u64)(hi >> 16) << 32);
#ifdef RSX_LOD_BIAS_KEY_CONTROL
    k.bias = 0u;
#else
    k.bias = rsx_sampler_float_bits(d->lod_bias);
#endif
    return k;
}

static inline int rsx_sampler_key_eq(rsx_sampler_key a, rsx_sampler_key b)
{
    return a.lo == b.lo && a.bias == b.bias;
}

/* From SET_TEXTURE_FILTER, _ADDRESS and _CONTROL0 as they are: min and mag
 * filter, the three wrap fields, both LODs, and (bias_on) the 13 bias bits. */
static inline u64 rsx_sampler_key_regs(u32 filter, u32 address, u32 control0, int bias_on)
{
    const u32 minf = (filter >> 16) & 7u, magf = (filter >> 24) & 7u;
    const u32 lod  = (control0 >> 7) & 0xFFFFFFu;       /* max then min LOD */
    u64 key = (u64)minf | ((u64)magf << 3)
            | ((u64)(address & 0x000F0F0Fu) << 6) | ((u64)lod << 26);
#ifndef RSX_LOD_BIAS_KEY_CONTROL
    if (bias_on) key |= (u64)(filter & 0x1FFFu) << 50;
#else
    (void)bias_on;
#endif
    return key;
}

/* A bias as a host sampler can take it: within +-max_bias, the device's
 * maxSamplerLodBias (Vulkan guarantees 2; desktop GPUs report 15 or 16). */
static inline float rsx_sampler_bias_clamp(float bias, float max_bias)
{
    if (!(max_bias > 0.0f)) return 0.0f;
    if (bias > max_bias) return max_bias;
    if (bias < -max_bias) return -max_bias;
    return bias;
}

#endif /* RSX_SAMPLER_KEY_H */
