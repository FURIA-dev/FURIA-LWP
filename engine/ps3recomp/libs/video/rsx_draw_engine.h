/*
 * ps3recomp - platform-neutral RSX draw engine over the register file
 *
 * The vtable backends in rsx_commands.c are driven by rsx_state, a curated
 * dirty-flag struct that models no primitive restart, no vertex textures and
 * no two-sided stencil, and whose setters fire only at SET_BEGIN_END. The
 * register-file dispatcher in rsx_dispatch.c has all of it already, in
 * portable C, behind the rsx_dispatch_sink interface. This engine implements
 * that sink and drives a backend through the record-oriented interface below,
 * so a title's frame reaches the host API the way the hardware issued it.
 *
 * The engine logic is carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has actually shipped on. That file is
 * vendored and is NOT touched: what moves here is the orchestration, and the
 * comments name the reference line numbers so the two can be compared. The
 * mathematics is already shared and already portable -- rsx_vertex_compact.c,
 * rsx_restart_cuts.h, rsx_texture_layout.c, the two decompilers.
 *
 * The split between engine and backend is semantic, at the granularity the
 * engine thinks in, not a 1:1 wrapper over one host API's calls: resources by
 * what they are for, pipelines from the two HLSL strings plus render state
 * plus the vertex layout, and per-draw binding of what a draw names. Resource
 * state tracking, descriptor lifetime and command encoding belong entirely to
 * the backend, which is why nothing here mentions a barrier.
 *
 * Handles are small integers owned by the backend; 0 always means "none".
 */
#ifndef PS3RECOMP_RSX_DRAW_ENGINE_H
#define PS3RECOMP_RSX_DRAW_ENGINE_H

#include "rsx_dispatch.h"
#include "rsx_primitives.h"
#include "rsx_texture_layout.h"
#include "rsx_vertex_compact.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- what the engine hands a backend ------------------------------------ */

/* Surface and texture formats the engine asks for. The texture side is
 * rsx_texfmt's classification, which rsx_texture_decode already produces host
 * rows for, so a backend maps one enum rather than two. */
typedef enum {
    RSX_BE_FMT_NONE = 0,
    RSX_BE_FMT_R8,
    RSX_BE_FMT_R8G8,
    RSX_BE_FMT_R8G8B8A8,      /* decoded colour: always R,G,B,A byte order */
    RSX_BE_FMT_BC1,
    RSX_BE_FMT_BC2,
    RSX_BE_FMT_BC3,
    RSX_BE_FMT_R16,
    RSX_BE_FMT_R16G16,
    RSX_BE_FMT_R16G16F,
    RSX_BE_FMT_R16G16B16A16F, /* SET_SURFACE_FORMAT 0xB, the HDR target    */
    RSX_BE_FMT_R32F,
    RSX_BE_FMT_R32G32B32A32F
} rsx_be_format;

/* One texture unit's sampler, decoded out of SET_TEXTURE_FILTER,
 * SET_TEXTURE_ADDRESS and SET_TEXTURE_CONTROL0 the way rsx_live_draw.c's
 * decode_sampler (1464-1487) reads them. The wrap fields stay as the guest's
 * own 1..8 codes because that is what both backends already translate. */
typedef struct rsx_be_sampler_desc {
    u8  min_linear, mag_linear, mip_linear, mip_present;
    u8  wrap_s, wrap_t, wrap_r;
    /* What the BORDER wrap returns outside 0..1, reduced to the colours
     * every backend can express: SET_TEXTURE_BORDER_COLOR read the way the
     * unit's format reads it (a depth format takes its depth from the low 24
     * bits). 0 transparent black (also the old behaviour), 1 opaque black,
     * 2 opaque white, 3 any other colour, which the backend clamps to the
     * edge texel instead -- nearer than black for the colours seen (a video
     * title's chroma planes border at 0x80, neutral). */
    u8  border;
    float min_lod, max_lod;
    /* SET_TEXTURE_FILTER [12:0], signed 4.8 fixed point (rsx_be_lod_bias):
     * -16 .. 16 - 1/256, added to the LOD the hardware computes. 0 when
     * RSX_ENGINE_LOD_BIAS=0 (rsx_draw_engine_lod_bias_on). */
    float lod_bias;
} rsx_be_sampler_desc;

/* SET_TEXTURE_FILTER's (and SET_VERTEX_TEXTURE_FILTER's) LOD bias, bits
 * [12:0], a signed 4.8 fixed-point number: 0x1E80 is -1.5, 0x1000 -16,
 * 0x0FFF 16 - 1/256. RPCS3 decodes it the same way (fragment_texture::bias). */
static inline float rsx_be_lod_bias(u32 filter)
{
    const int raw = (int)(filter & 0x1FFFu);
    return (float)(raw - ((raw & 0x1000) ? 0x2000 : 0)) / 256.0f;
}

/* Whether samplers carry the guest's LOD bias: on unless RSX_ENGINE_LOD_BIAS=0,
 * read when the engine starts (rsx_draw_engine_init; on first use if it has
 * not). Off restores the sampling from before the bias was applied, for
 * comparisons. */
int rsx_draw_engine_lod_bias_on(void);

/* The NV4097 render state a pipeline is built from: rsx_live_draw.c's
 * render_state_t (1312-1327) with the D3D12 enums left undecoded, since the
 * guest values are the portable form and each backend has its own table.
 * The stencil REFERENCE is deliberately absent -- it is set on the encoder,
 * not baked into the pipeline, and so is not part of the pipeline key. */
typedef struct rsx_be_render_state {
    u32 alpha_test_enable, alpha_func, alpha_ref_raw, alpha_ref_format;
    u32 blend_enable, sf_rgb, df_rgb, sf_a, df_a, eq_rgb, eq_a;
    u32 depth_test, depth_write, depth_func;
    u32 cull_enable, cull_face, front_face;
    u32 color_mask;
    /* Targets 1..3 of an MRT set: COLOR_MASK_MRT (0x0370), one nibble per
     * target at [4i..4i+3] = A,R,G,B, and BLEND_ENABLE_MRT (0x036C), bit i.
     * Target 0 keeps color_mask/blend_enable. Both reset to 0 (RPCS3). */
    u32 color_mask_mrt, blend_mrt;
    u32 rt_fp16;                    /* the target is an FP16 HDR surface */
    u32 stencil_enable, stencil_two_sided;
    u32 depth_bounds_test;          /* SET_DEPTH_BOUNDS_TEST_ENABLE */
    u32 s_func, s_func_mask, s_write_mask, s_fail, s_zfail, s_zpass;
    u32 bs_func, bs_fail, bs_zfail, bs_zpass;
} rsx_be_render_state;

/* submit_and_wait reasons, for a backend that wants to log or count them. */
#define RSX_BE_FLUSH_VERTEX_RING     0
#define RSX_BE_FLUSH_GUEST_REFERENCE 1
#define RSX_BE_FLUSH_SHUTDOWN        2

/* clear_depth_stencil flags */
#define RSX_BE_CLEAR_DEPTH   0x1u
#define RSX_BE_CLEAR_STENCIL 0x2u

#define RSX_BE_MAX_TEXTURES        RSX_DSP_NUM_TEXTURES
#define RSX_BE_MAX_VERTEX_TEXTURES RSX_DSP_NUM_VERTEX_TEXTURES
/* Colour targets a draw can name: A alone, or an MRT set of A, B, C and D. */
#define RSX_BE_MAX_COLOR_TARGETS   4

/* How many distinct guest textures the engine keeps before it evicts the
 * least recently used one. Public so the eviction test can be exact about
 * where the boundary is rather than assuming a number. */
#define RSX_DRAW_ENGINE_TEXTURE_CACHE 1024

/* ---- the backend interface ---------------------------------------------- */

#define RSX_BE_HAS_COLOR_SNAPSHOT 1
/* What made a backend submit to the GPU or wait for it (frame_stats). */
enum {
    RSX_BE_CAUSE_DRAW,      /* draw: a full batch, or an unbatched draw */
    RSX_BE_CAUSE_TEXTURE,   /* texture_create / texture_upload */
    RSX_BE_CAUSE_TARGET,    /* target create, clear, write */
    RSX_BE_CAUSE_SNAPSHOT,  /* surface_view, color_snapshot, depth_snapshot */
    RSX_BE_CAUSE_RELEASE,   /* any *_release */
    RSX_BE_CAUSE_SYNC,      /* submit_and_wait, readback, depth_readback */
    RSX_BE_CAUSE_PRESENT,
    RSX_BE_CAUSE_OTHER,     /* pipelines, binds, init, shutdown */
    RSX_BE_CAUSE_COUNT
};

typedef struct rsx_be_frame_stats {
    u32 submits[RSX_BE_CAUSE_COUNT];
    u64 wait_us[RSX_BE_CAUSE_COUNT];
    u32 passes;             /* render passes (encoders) begun */
} rsx_be_frame_stats;

typedef struct rsx_draw_backend {
    void* user;

    /* Lifecycle and submission. submit_and_wait is fully synchronous: the
     * engine recycles its staging the moment it returns, which is the same
     * contract as rsx_live_draw.c's ld_flush (1659-1736). */
    int  (*init)(void* user, u32 width, u32 height);
    void (*shutdown)(void* user);
    void (*submit_and_wait)(void* user, u32 reason);

    /* Textures. `remap` is the raw TEXTURE_CONTROL1 crossbar and `rsx_fmt`
     * the SET_TEXTURE_FORMAT byte it is decoded against, because the crossbar
     * is a property of the view rather than of the pixels. Levels arrive one
     * upload each, already decoded to host rows by rsx_texture_decode. */
    u32  (*texture_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                           u32 mips, u32 faces, u32 remap, u32 rsx_fmt);
    void (*texture_upload)(void* user, u32 texture, u32 face, u32 mip,
                           u32 w, u32 h, const void* src, u32 row_bytes,
                           u32 rows);
    void (*texture_release)(void* user, u32 texture);

    /* Colour targets. `seed` is the guest's own bytes for the surface,
     * decoded to R,G,B,A rows, or NULL when they could not be resolved: a
     * title CPU-initialises its render targets and then samples them before
     * anything draws into them, which is why the D3D12 backend's off_rt_get
     * seeds a new target the same way. */
    u32  (*color_target_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                                const void* seed, u32 seed_row_bytes);
    void (*color_target_release)(void* user, u32 surface);
    /* Optional. Write R,G,B,A rows into a rectangle of a colour target: pixels
     * the guest put there outside any draw, with a 2D transfer. NULL when the
     * backend cannot, and the engine then leaves the target as it is. */
    void (*color_target_write)(void* user, u32 surface, u32 x, u32 y, u32 w,
                               u32 h, const void* rows, u32 row_bytes);
    /* A texture handle for a colour target a texture unit names, wearing that
     * unit's TEXTURE_CONTROL1 crossbar. An uploaded texture bakes the crossbar
     * in when it is decoded, so only a surface bind needs this; 0 means the
     * backend has no view and the engine binds the target itself. */
    u32  (*surface_view)(void* user, u32 surface, u32 remap, u32 rsx_format);

    /* One depth target per guest zeta address. */
    u32  (*depth_target_create)(void* user, u32 w, u32 h);
    void (*depth_target_release)(void* user, u32 depth);
    /* Resolve a depth target into a sampleable texture and return it; 0 when
     * the backend cannot. The engine only asks after a depth-writing draw. */
    u32  (*depth_snapshot)(void* user, u32 depth, u32 w, u32 h);

    /* Pipelines, from the decompilers' HLSL plus the state that selects a
     * variant. This is the one call that hides D3DCompile against glslang
     * plus spirv-cross plus -newLibraryWithSource:, and the input layout with
     * it. 0 means the pair could not be built; the engine caches that.
     *
     * `rt_count` is how many colour attachments the pass will have, and every
     * one of them takes target A's blend and colour mask: a zero-initialised
     * secondary attachment writes nothing at all, which would leave a
     * deferred pass with only its first G-buffer plane. It is part of the
     * engine's pipeline key, because a host API matches a pipeline's
     * attachments against the pass it is encoded in. */
    u32  (*pipeline_create)(void* user, const char* vs_hlsl, const char* ps_hlsl,
                            const rsx_be_render_state* rs,
                            const rsx_vertex_layout_plan* layout,
                            u32 vertex_stride, rsx_be_format rt_fmt,
                            u32 rt_count);
    void (*pipeline_release)(void* user, u32 pipeline);

    /* Per-draw binding. The backend owns every ring the D3D12 engine used to
     * own itself, so the engine hands over CPU-side arrays and never mentions
     * a descriptor. */
    /* The colour targets this draw writes, and the depth attachment under
     * them. `count` is 1 for an ordinary draw and up to
     * RSX_BE_MAX_COLOR_TARGETS for an MRT set, whose members are all target
     * A's size and format -- the rule both render paths bind by, and the one
     * a host API enforces on a pass's attachments. */
    void (*bind_targets)(void* user, const u32* surfaces, u32 count, u32 depth);
    void (*bind_pipeline)(void* user, u32 pipeline);
    void (*bind_vs_constants)(void* user, const void* data, u32 bytes);
    void (*bind_ps_constants)(void* user, const void* data, u32 bytes);
    void (*bind_textures)(void* user, const u32* textures,
                          const rsx_be_sampler_desc* samplers, u32 mask);
    void (*bind_vertex_textures)(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask);
    void (*set_viewport)(void* user, float x, float y, float w, float h);
    void (*set_scissor)(void* user, u32 x, u32 y, u32 w, u32 h);
    void (*set_stencil_ref)(void* user, u32 ref);
    /* Optional: the depth bounds for the next draw, called before every
     * draw like the stencil reference. The test itself is pipeline state
     * (rsx_be_render_state.depth_bounds_test); a backend that leaves this
     * NULL draws as if the test were off. */
    void (*set_depth_bounds)(void* user, float min, float max);
    /* Optional: the constant colour the CONSTANT_COLOR/ALPHA blend factors
     * (0x8001..0x8004) read, RGBA, for the next draw. SET_BLEND_COLOR 0x031C
     * is A8R8G8B8, or on an FP16 target R and G as halves, with B and A in
     * SET_BLEND_COLOR2 0x037C (RPCS3 get_constant_blend_colors). */
    void (*set_blend_constants)(void* user, const float rgba[4]);
    /* Optional. The NV4097 polygon offset for the next draw, called before
     * every draw like the stencil reference (SET_POLY_OFFSET_{POINT,LINE,
     * FILL}_ENABLE 0x0A60/0x0A64/0x0A68, SCALE_FACTOR 0x0A78, BIAS 0x0A7C).
     * glPolygonOffset's terms: `slope` multiplies the primitive's maximum
     * depth slope and `units` the smallest resolvable difference of a depth
     * buffer of `depth_bits` bits (16 for Z16, 24 for Z24S8), so a backend
     * whose depth format is another converts the units. Both are 0 when the
     * offset is off. Left NULL, every draw is drawn without it. */
    void (*set_depth_bias)(void* user, float slope, float units, u32 depth_bits);
    /* One draw. `indices` is NULL for a non-indexed one. Everything the
     * hardware has and the host does not -- quads, quad strips, fans,
     * polygons -- has already been expanded into a triangle list by the time
     * it gets here, so the topology is only ever one a host API has. */
    void (*draw)(void* user, rsx_topology topology, const void* vertices,
                 u32 vertex_count, u32 stride, const u32* indices,
                 u32 index_count);
    /* Optional. Called once per draw, before its indices are written and
     * before `draw`. A nonzero `tag` says this draw's vertices and indices
     * are the same bytes as every earlier draw given that tag (the engine's
     * vertex cache), so the backend may keep them in GPU memory and draw from
     * there. It returns 1 when it already holds them: the engine then skips
     * writing the indices and `draw` must not read `indices`. 0 untags. */
    int (*geometry_tag)(void* user, u64 tag);

    /* Clears, which are ordered against draws rather than folded into a pass:
     * a title draws the world, clears depth, and draws the weapon over it. */
    void (*clear_color)(void* user, u32 surface, const float rgba[4]);
    void (*clear_depth_stencil)(void* user, u32 depth, u32 flags,
                                float depth_value, u8 stencil);

    /* Present the named surface, and read a rectangle of one back. The rows
     * come back in the format the target was created with, so R,G,B,A for an
     * ordinary colour surface. */
    void (*present)(void* user, u32 surface);
    void (*readback)(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                     void* out, u32 out_pitch);

    /* Optional: read a rectangle of a depth target back as floats in [0, 1],
     * `out_pitch` bytes per row. Returns 0 on success. The engine uses it to
     * store a depth buffer into guest memory when a texture reads those bytes
     * in a format of its own (a D24S8 buffer as A8R8G8B8, a Z16 shadow map as
     * DEPTH16); left NULL, such a texture reads guest memory as it is. */
    int  (*depth_readback)(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                           float* out, u32 out_pitch);
    /* Optional same-target colour feedback. Return a fresh, immutable texture
     * of the target's full physical extent and storage format. Its GPU copy
     * must execute after all preceding writes and before the next draw. The
     * engine owns the returned handle and releases it with texture_release.
     * 0 rejects the consuming draw; NULL retains the legacy guest-upload route. */
    u32 (*color_snapshot)(void* user, u32 surface);
    /* Optional. The top-left w x h of colour target `surface` copied into
     * level `mip` of `texture` (a texture_create of the target's format), on
     * the GPU in command order: after the draws so far, before the next. A
     * mip chain the title renders level by level is assembled this way.
     * 0 when the backend cannot; NULL sends each level through guest memory
     * (a readback a level). */
    int (*texture_copy_target)(void* user, u32 texture, u32 mip, u32 surface,
                               u32 w, u32 h);
    /* Optional. A handle that samples texture, colour target or view
     * `handle` with the same swizzle through an sRGB format: R, G and B
     * decoded to linear per texel, before filtering, A as stored. Units
     * whose gamma bits are exactly RGB on an identity crossbar are bound
     * this way (RPCS3's hw_SRGB_possible) instead of decoding the filtered
     * value in the pixel program, which darkens filtered texels. 0 when the
     * format has no sRGB form (the unit is then bound undecoded). */
    u32 (*srgb_view)(void* user, u32 handle);

    /* Optional. 3D textures (SET_TEXTURE_FORMAT dimension 3, CONTROL3 depth):
     * a volume of `depth` slices per level, each slice one upload of decoded
     * rows. A backend that leaves these NULL gets the first slice as a 2D
     * texture through texture_create/texture_upload, as before. */
    u32  (*texture_create_3d)(void* user, rsx_be_format fmt, u32 w, u32 h,
                              u32 depth, u32 mips, u32 remap, u32 rsx_fmt);
    void (*texture_upload_3d)(void* user, u32 texture, u32 z, u32 mip,
                              u32 w, u32 h, const void* src, u32 row_bytes);
    /* Nonzero when texture_upload is ordered after every draw already handed
     * to the backend, so rewriting a texture those draws sample is safe. The
     * engine then refreshes a changed 2D texture in place instead of creating
     * a new one and releasing the old (an allocation, a free and a wait for
     * the GPU each time). Zero keeps the create-and-swap. */
    int texture_upload_ordered;
    /* Optional. A depth target's top-left w x h read as a texture of base
     * format `rsx_fmt` reads the bytes the zeta holds: a fresh texture (a
     * colour target for surface_view) whose texel is what depth_readback,
     * stored as eng_zdepth_to_guest stores it and decoded, gives.
     *  - A8R8G8B8 (0x85) of a Z24S8 zeta: R8G8B8A8, R = depth bits 15..8,
     *    G = bits 7..0, B = 0 (the stencil byte), A = bits 23..16, with
     *    round(depth * 0xFFFFFF) taken exactly;
     *  - DEPTH16 (0x92) of a Z16 zeta: R16 unorm of round(depth * 0xFFFF).
     * Any other format: 0. Made in command order, like
     * depth_snapshot, so no wait, and from the depth the draws so far left,
     * which may be the target the current pass still attaches; the engine
     * owns the handle. 0 when the backend cannot; NULL keeps the store
     * through guest memory. */
    u32  (*depth_as_color)(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt);

    /* Optional, both or neither: clear_color and clear_depth_stencil limited
     * to the rectangle (x, y, w, h) of the target, in the engine's pixels
     * (the sample grid of an antialiased surface), w and h never 0. RSX
     * clears only what the scissor and the surface clip let through: a
     * split-screen title renders the left view, then clears and renders the
     * right one in the same target with the scissor on that half. The engine
     * calls these only for a clear whose scissor leaves part of the clip
     * alone; left NULL, such a clear covers the whole target, as before. */
    void (*clear_color_rect)(void* user, u32 surface, const float rgba[4],
                             u32 x, u32 y, u32 w, u32 h);
    void (*clear_depth_stencil_rect)(void* user, u32 depth, u32 flags,
                                     float depth_value, u8 stencil,
                                     u32 x, u32 y, u32 w, u32 h);

    /* Optional: the queue submissions made and the microseconds spent
     * blocked on the GPU since the previous call, which starts them again,
     * by what made the backend submit. Read once per present for
     * RSX_ENGINE_FRAME_STATS; NULL reports 0. */
    void (*frame_stats)(void* user, rsx_be_frame_stats* out);

    /* Optional, both or neither: multisampled rendering of antialiased
     * surfaces (SURFACE_FORMAT antialias 3/4/5). Everywhere else in this
     * interface such a surface stays one target at its sample grid (2x1 or
     * 2x2 texels per pixel, as guest memory holds it), and so do the viewport
     * and scissor the engine sets. A backend that answers nonzero from
     * `multisample_targets` (asked once) draws into it multisampled at pixel
     * resolution instead, shading every sample at its own position as RSX
     * does, and lays the samples out on that grid whenever anything reads
     * it; the engine then leaves WPOS in pixels. Before each draw's
     * bind_targets the engine passes the draw's grid and the raw
     * ANTI_ALIASING_CONTROL (0x1D7C: enable, alpha to coverage, alpha to
     * one, sample mask). Left NULL, an antialiased surface is rasterized at
     * its sample grid, one shade per sample position. */
    int  (*multisample_targets)(void* user);
    void (*set_sample_grid)(void* user, u32 sx, u32 sy, u32 aa_control);

    /* Optional, with the two above: the samples to draw the next draw with
     * when its target set is declared single-sampled (grid 1x1): 2, 4 or 8; 0
     * or 1: as declared. Called before set_sample_grid for every draw, and
     * only while RSX_ENGINE_FORCE_MSAA, _KEY or _CYCLE is set (rsx_draw_engine.c,
     * eng_force_ms). The backend draws such a set into multisampled twins at
     * the targets' own size; everywhere else the targets stay what the guest
     * declared: whatever reads, copies or presents one gets its resolved
     * image (the average of a pixel's samples; depth: sample 0). Not what
     * RSX does. */
    void (*set_forced_samples)(void* user, u32 samples);

    /* Optional, with set_forced_samples: the forced count (0 off, 2, 4, 8) the
     * draws of the frame now starting are handed, called at the frame
     * boundary (after `present`) when it changes while running (the key or
     * RSX_ENGINE_FORCE_MSAA_CYCLE). The backend resolves the twins of another
     * count into their targets and drops them once nothing submitted uses them. */
    void (*forced_samples_switch)(void* user, u32 samples);

    /* Optional: 0 when the backend cannot draw forced twins of `samples`
     * samples; the engine then halves the count (8 -> 4 -> 2). Any thread. */
    int  (*forced_samples_ok)(void* user, u32 samples);

    /* Optional, both or neither: `readback` in two halves, so a thread that
     * faulted on a protected target waits for the GPU without holding the
     * engine. readback_begin records the copy in command order and submits
     * it (0: cannot, use readback); readback_wait, from any thread and
     * without the engine's lock, waits for that copy and writes the rows as
     * readback does (out NULL drops them). Every ticket is waited once. */
    u32  (*readback_begin)(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h);
    int  (*readback_wait)(void* user, u32 ticket, void* out, u32 out_pitch);

    /* Optional: 1 when the backend takes shader-side vertex fetch. Such a
     * pipeline is created with `vertex_stride` 0 and a vertex shader that
     * reads `rsx_vfetch` (rsx_vp_apply_shader_fetch); its draws pass the
     * rsx_vertex_shader_fetch bytes as `vertices`, their size as
     * `vertex_count` and `stride` 0, always with indices. */
    int  (*shader_fetch)(void* user);

    /* Optional, with shader_fetch: room for the next draw's `bytes` bytes of
     * shader-fetch source, written by the engine in place (they would
     * otherwise be built in the engine's buffer and copied by `draw`), or
     * NULL. The engine passes the pointer back as that draw's `vertices`;
     * the bytes stay readable until then, and a draw that never comes costs
     * only the room. */
    void* (*vertex_stage)(void* user, u32 bytes);

    /* Optional: bind_vs_constants for a file that differs from the one bound
     * last (by bind_vs_constants or this, with the same `bytes`) only in the
     * 16-constant blocks of `blocks` (bit b: bytes 256b..256b+255) and, when
     * `tail`, in the bytes past the 512 constants (the viewport transform).
     * `data` is the whole file, as bind_vs_constants takes it; the backend may
     * read only those parts. With RSX_ENGINE_VS_DIRTY=1 the engine calls it
     * after an upload instead of bind_vs_constants; NULL keeps whole binds. */
    void (*update_vs_constants)(void* user, const void* data, u32 bytes, u32 blocks, int tail);

} rsx_draw_backend;

/* ---- the engine --------------------------------------------------------- */

/* Register the backend the engine drives. Passing NULL unregisters it. */
void rsx_draw_engine_set_backend(const rsx_draw_backend* backend);

/* Is the engine the path this run takes? True when PS3RECOMP_RSX_ENGINE names
 * "dispatch" (or the backend asked for it by default) and a backend has been
 * registered. Read once and cached, so it is cheap in the FIFO walker. */
int  rsx_draw_engine_enabled(void);

/* Called by a backend that wants the engine to be the default path with no
 * environment set. PS3RECOMP_RSX_ENGINE=vtable still turns it off. */
void rsx_draw_engine_set_default(int on);

/* A runner with its own RSX IO map supplies its address resolver before init.
 * NULL restores the toolkit's cellGcm mapping. */
void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user);

int  rsx_draw_engine_init(u32 width, u32 height);
void rsx_draw_engine_shutdown(void);

/* One FIFO method, with its subchannel bits still on: the engine masks them
 * out itself, as rsx_live_draw_method (6902-6976) does, because a title whose
 * SPU-built command lists bind NV4097 to another subchannel would otherwise
 * write its state into the wrong register bank. */
void rsx_draw_engine_method(u32 method, u32 arg);
/* `count` big-endian FIFO words at `be` for 3D methods (subchannel bits
 * allowed), incrementing or not: rsx_draw_engine_method on each, one lock. */
void rsx_draw_engine_method_run(u32 method, u32 count, const u8* be, int incr);
/* A stretch of FIFO words, headers included (rsx_dispatch_fifo_span), under
 * the same lock: the caller fills `sp` but its yield, which is the engine's
 * (a thread waiting at the lock). Returns the words taken; 0 leaves them all
 * to the caller. */
u32 rsx_draw_engine_fifo_span(const u8* be, u32 words, rsx_fifo_span* sp);

/* The caller of rsx_draw_engine_method_run is done with its series of runs
 * for now (it is about to wait, or to do something that is not a run): with
 * RSX_ENGINE_RUN_HOLD=1 the engine kept its lock for the next run, and lets
 * go here. Cheap and harmless when nothing is kept. */
void rsx_draw_engine_run_release(void);

/* cellGcmSetDisplayBuffer, so the flip can resolve a buffer id to a surface
 * the engine has actually rendered rather than to whatever is bound. */
void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height);

/* The guest's SET_REFERENCE sync point: submit and wait, so a title spinning
 * on its fence sees the GPU catch up. */
void rsx_draw_engine_flush(void);

/* Present whatever the frame has recorded, for a host that drives the flip
 * itself rather than through the FIFO's 0xE944. */
void rsx_draw_engine_present(void);
/* A runner retiring a queued flip names the buffer explicitly. */
void rsx_draw_engine_present_buffer(u32 buffer_id);
/* A flip the engine never sees as 0xE944 (a 0xFEAD driver word or the SetFlip
 * HLE, both handled by cellGcmSys): remember the buffer for the host's next
 * rsx_draw_engine_present() without presenting now. */
void rsx_draw_engine_note_flip(u32 buffer_id);

/* Guest memory and the surfaces the engine renders on the host GPU, kept
 * coherent around a 2D transfer (NV3089) that the FIFO walker performs on
 * guest memory. A title copies its rendered scene out to main memory for
 * post-processing, back into VRAM, and into its display buffer with such
 * transfers; on the engine those pixels exist only on the GPU.
 *
 * Before the transfer reads guest bytes, guest_read writes the pixels of any
 * engine surface in that rectangle back to guest memory. After it writes,
 * guest_wrote pushes the guest bytes into any engine surface the rectangle
 * falls in. `offset` is the rectangle's first byte, `pitch` the guest row
 * pitch, `w` and `h` in 32-bit pixels. Only 8-bit-per-channel surfaces laid
 * out with the same pitch take part; anything else is left alone. */
void rsx_draw_engine_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h);

/* The guest can now see that the GPU finished what it was given (a semaphore
 * release, a reference update, a flip): store the colour targets PS3RECOMP_ENG_WRITE_COLOR has
 * queued, with one GPU wait. */
void rsx_draw_engine_guest_fence(void);
void rsx_draw_engine_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h);

/* --- test hooks ---------------------------------------------------------- */

/* Draws that ran the guest's OWN programs in the last presented frame. A draw
 * through the built-in pair is not one of them. */
u32  rsx_draw_engine_guest_draws(void);

/* Every draw the backend was given in the last presented frame, built-in
 * pair included: the count a window caption shows. */
u32  rsx_draw_engine_last_draws(void);

/* RSX_ENGINE_FORCE_MSAA while running (rsx_draw_engine.c, eng_force_ms):
 * the window's key asks for the next forced count, off -> 2 -> 4 -> 8 -> off,
 * from the next frame on; any thread. Only with RSX_ENGINE_FORCE_MSAA_KEY=1:
 * otherwise nothing changes and it returns -1; else the count asked for.
 * rsx_draw_engine_force_msaa_mode: the count the current frame's draws are
 * forced to. rsx_draw_engine_msaa_caption: the caption's antialiasing part
 * for the frames since the last call (rsx_caption_msaa.h); any thread. */
int  rsx_draw_engine_force_msaa_key(void);
int  rsx_draw_engine_force_msaa_mode(void);
const char* rsx_draw_engine_msaa_caption(void);

/* The centre pixel of the surface the last flip presented, as A8R8G8B8 --
 * the convention the RSX clear colour arrives in, so a host can compare the
 * two. Zero when nothing has been presented or the surface is not an
 * 8-bit-per-channel one. */
u32  rsx_draw_engine_readback_center(void);

/* ---- pieces the engine exposes for its own tests ------------------------ */
/*
 * These are the neutral parts the unit tests in libs/video/tests exercise
 * without a GPU: the surface set's keying, the texture cache's revalidation
 * and eviction, the pipeline key's stability, and restart-cut expansion.
 */

/* Decode the NV4097 render state out of the register file. */
void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* out);

/* Fold the structural render state into a pipeline key. The alpha REFERENCE
 * and everything else that lives in a constant buffer are deliberately left
 * out, so a title changing constants per draw does not multiply pipelines --
 * rsx_live_draw.c's ld_hash_structural_render_state (3148-3187). */
u64  rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash);
/* RSX_ENGINE_PIPE_MEMO: lookups answered from the memo, lookups derived, and
 * (mode 2) answers that differed from the derivation. */
void rsx_draw_engine_pipe_memo_stats(u32 out[3]);
/* RSX_ENGINE_VS_DIRTY: constant files handed over by their changed blocks,
 * handed over whole, and (mode 2) files whose blocks differed from a whole copy. */
void rsx_draw_engine_vs_dirty_stats(u32 out[3]);
/* RSX_ENGINE_PM_GROUPS (mode 2 of the memo): keys kept by groups that differed
 * from the key built whole. */
u32  rsx_draw_engine_pm_groups_stale(void);
/* RSX_ENGINE_TEXHASH_FULL_MAX: cached-texture checks that asked the write
 * watch, those hashed in full instead, and (RSX_ENGINE_TEXHASH_FULL_CHECK)
 * the watch's answers beside them: written with the same hash, unwritten
 * with a different hash (a finding). */
void rsx_draw_engine_texhash_stats(u32 out[4]);

/* How many indices the topology expansion produces for `source_refs`
 * references cut at `cuts`, and the indices themselves. `indices` must have
 * room for the count. Triangle strips alternate winding per segment; a quad
 * strip pairs its vertices from each segment's own start, and a polygon is a
 * fan around each segment's own first vertex. */
u32  rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                          const u32* cuts, u32 cut_count);
void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_DRAW_ENGINE_H */
