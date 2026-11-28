/* frame.rec (tools/recorder/fury_record.c): one frame as the ps3recomp draw
 * engine handed it to its backend. Shared with the wallpaper's player.
 * Little-endian: 'FREC', u32 FREC_VERSION, then { u32 op, u32 bytes, payload }. */
#ifndef FURY_REC_H
#define FURY_REC_H
#include <stdint.h>

#define FREC_VERSION 5u   /* 5: rec_unit.lod_bias */

enum {
    REC_INIT = 1,            /* u32 w, h */
    REC_TEXTURE_CREATE,      /* u32 id, fmt (rsx_be_format), w, h, mips, faces, remap, rsx_fmt,
                                sel[4] as REC_SURFACE_VIEW's: the view's swizzle */
    REC_TEXTURE_UPLOAD,      /* u32 id, face, mip, w, h, row_bytes, rows; rows */
    REC_TARGET_CREATE,       /* u32 id, fmt, w, h, seed_row_bytes, seed_rows; seed rows (R,G,B,A) */
    REC_TARGET_WRITE,        /* u32 id, x, y, w, h, row_bytes; rows */
    REC_SURFACE_VIEW,        /* u32 id, surface, remap (TEXTURE_CONTROL1), rsx_fmt,
                                sel[4]: outputs A, R, G, B each take channel 0..3 = R, G, B, A
                                of the target, or REC_SEL_ZERO / REC_SEL_ONE */
    REC_DEPTH_CREATE,        /* u32 id, w, h */
    REC_PIPELINE,            /* rec_pipeline; vs HLSL\0; ps HLSL\0 */
    REC_BIND_TARGETS,        /* u32 count, depth, surface[4] */
    REC_BIND_PIPELINE,       /* u32 id */
    REC_VS_CONST,            /* float4 c[512], then the viewport transform float[8] */
    REC_PS_CONST,            /* float4 inline constant[n], then alpha ref / WPOS float4 */
    REC_BIND_TEXTURES,       /* rec_textures */
    REC_BIND_VTEXTURES,      /* rec_textures (4 units) */
    REC_VIEWPORT,            /* float x, y, w, h */
    REC_SCISSOR,             /* u32 x, y, w, h */
    REC_STENCIL_REF,         /* u32 */
    REC_DEPTH_BOUNDS,        /* float min, max */
    REC_BLEND_CONST,         /* float rgba[4] */
    REC_DEPTH_BIAS,          /* float slope, units; u32 depth bits */
    REC_DRAW,                /* u32 topology (rsx_topology), vertex_count, stride, index_count; vertices; u32 indices */
    REC_CLEAR_COLOR,         /* u32 surface; float rgba[4] */
    REC_CLEAR_DS,            /* u32 depth, flags; float z; u32 stencil */
    REC_CLEAR_COLOR_RECT,    /* u32 surface; float rgba[4]; u32 x, y, w, h */
    REC_CLEAR_DS_RECT,       /* u32 depth, flags; float z; u32 stencil, x, y, w, h */
    REC_PRESENT,             /* u32 surface */
    REC_COLOR_SNAPSHOT,      /* u32 new texture id, surface: a copy of the surface as it is now */
    REC_COPY_TARGET,         /* u32 texture, mip, surface, w, h */
    REC_RELEASE,             /* u32 id */
    REC_MARK,                /* u32 draw number (1-based) whose END follows */
    REC_SAMPLE_GRID,         /* u32 sx, sy, ANTI_ALIASING_CONTROL: the next draw's (before its
                                REC_BIND_TARGETS); sx*sy > 1 draws multisampled at pixel size */
    REC_SRGB_VIEW,           /* u32 id, handle: `handle` (texture, target or view) read through
                                its sRGB format, same swizzle */
};

/* frame.spv ids of the antialiased-target conversions (rsx_vulkan_backend.c
 * vk_ms_*): REC_MS_PROGRAM + op * 2 + (2x2 ? 1 : 0). */
#define REC_MS_PROGRAM 0xFFFF0000u
enum { REC_MS_CRES, REC_MS_CUNRES, REC_MS_DRES, REC_MS_DUNRES, REC_MS_OPS };

/* A REC_MARK value at or above REC_VARIANT_MARK opens no draw of the frame but
 * a variant of draw (value & 0xFF): REC_VARIANT_MARK | k << 8 | draw, k >= 1.
 * Its records give that draw another pipeline and constants (another record's
 * draw, tools/rec_splice.py variants), the rest of its state as the draw has
 * it; its DRAW carries one point. Recorders never write one; a replay skips
 * them, the live player keeps them for the instanced draw (Player). */
#define REC_VARIANT_MARK 0xFFFE0000u

#define REC_SEL_ZERO 4u   /* RSX_REMAP_ZERO / RSX_REMAP_ONE of rsx_texture_layout.h */
#define REC_SEL_ONE  5u

typedef struct rec_pipeline {
    uint32_t id;
    uint32_t rs[34];             /* rsx_be_render_state, field order of rsx_draw_engine.h */
    uint32_t layout_count, layout_mask, stride;
    uint8_t  layout_attrs[16];   /* RSX attribute of each float4 slot */
    uint32_t rt_fmt, rt_count;
    uint32_t vs_bytes, ps_bytes; /* the two HLSL strings that follow, NUL included */
} rec_pipeline;

typedef struct rec_unit {
    uint32_t handle;
    uint8_t  min_linear, mag_linear, mip_linear, mip_present;
    uint8_t  wrap_s, wrap_t, wrap_r, border;   /* wraps: SET_TEXTURE_ADDRESS codes 1..8 */
    float    min_lod, max_lod;
    float    lod_bias;      /* rsx_be_sampler_desc.lod_bias: SET_TEXTURE_FILTER [12:0], signed 4.8 */
} rec_unit;

typedef struct rec_textures {
    uint32_t mask;
    rec_unit unit[16];
} rec_textures;

#endif
