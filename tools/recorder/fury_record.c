/*
 * fury_record - replay an RPCS3 capture through the ps3recomp draw engine
 * (engine/ps3recomp, the port's RSX semantics) and record, instead of
 * drawing, every call the engine makes to its backend. The result,
 * frame.rec, is the frame in host terms (targets, textures, pipelines with
 * their final HLSL, samplers, constants, viewport, draws) for the
 * wallpaper's player (src/) to draw. Offline only: nothing of the engine
 * runs in the wallpaper.
 *
 *   fury_record <capture.stream> <out frame.rec> [--only N]
 *
 * --only N keeps every state method but runs draw N alone: earlier draws and
 * their clears are dropped, so what draw N samples and the target it starts
 * from come from the capture's memory (RPCS3's), not from this replay. That
 * tests one draw against the capture without the draws before it.
 *
 * <capture.stream>: tools/rrc_stream.py, fed by capture.h.
 *
 * frame.rec: 'FREC', u32 version, then records { u32 op, u32 bytes,
 * payload } as written by the rec_* functions below (op numbers in
 * fury_rec.h).
 */
#include "rsx_draw_engine.h"
#include "fury_rec.h"
#include "rsx_texture_layout.h"
#include "capture.h"

_Static_assert(sizeof(((rec_pipeline*)0)->rs) == sizeof(rsx_be_render_state), "rec_pipeline.rs");
_Static_assert(REC_SEL_ZERO == RSX_REMAP_ZERO && REC_SEL_ONE == RSX_REMAP_ONE, "REC_SEL");

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- output ------------------------------------------------------------ */
static FILE* s_out;
static u32 s_ids;
/* Per id: the rsx_be_format of a texture or target, the target of a view
 * (b_srgb_view's base). */
#define MAX_IDS (1u << 16)
static u8 s_fmt[MAX_IDS];
static u32 s_owner[MAX_IDS];
#define NOTE(id, f, o) do { if ((id) < MAX_IDS) { s_fmt[id] = (u8)(f); s_owner[id] = (o); } } while (0)

static void rec(u32 op, const void* a, u32 an, const void* b, u32 bn, const void* c, u32 cn)
{
    const u32 h[2] = { op, an + bn + cn };
    fwrite(h, 4, 2, s_out);
    if (an) fwrite(a, 1, an, s_out);
    if (bn) fwrite(b, 1, bn, s_out);
    if (cn) fwrite(c, 1, cn, s_out);
}

#define REC_WORDS(op, ...) do { const u32 w_[] = { __VA_ARGS__ }; rec(op, w_, sizeof w_, NULL, 0, NULL, 0); } while (0)

/* ---- the recording backend ---------------------------------------------- */
static int b_init(void* u, u32 w, u32 h) { (void)u; REC_WORDS(REC_INIT, w, h); return 0; }
static void b_shutdown(void* u) { (void)u; }
static void b_submit(void* u, u32 why) { (void)u; (void)why; }

static u32 b_texture_create(void* u, rsx_be_format f, u32 w, u32 h, u32 mips, u32 faces,
                            u32 remap, u32 rsx_fmt)
{
    (void)u; const u32 id = ++s_ids;
    /* The crossbar is the view's, for uploaded textures too (vk_remap). */
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    REC_WORDS(REC_TEXTURE_CREATE, id, (u32)f, w, h, mips, faces, remap, rsx_fmt, sel[0], sel[1], sel[2], sel[3]);
    NOTE(id, f, 0);
    return id;
}
static void b_texture_upload(void* u, u32 t, u32 face, u32 mip, u32 w, u32 h, const void* src,
                             u32 row_bytes, u32 rows)
{
    (void)u; const u32 hd[7] = { t, face, mip, w, h, row_bytes, rows };
    rec(REC_TEXTURE_UPLOAD, hd, sizeof hd, src, row_bytes * rows, NULL, 0);
}
static void b_release(u32 id);
static void b_texture_release(void* u, u32 t) { (void)u; b_release(t); }

static u32 b_target_create(void* u, rsx_be_format f, u32 w, u32 h, const void* seed, u32 seed_row)
{
    (void)u; const u32 id = ++s_ids;
    const u32 hd[6] = { id, (u32)f, w, h, seed ? seed_row : 0, seed ? h : 0 };
    rec(REC_TARGET_CREATE, hd, sizeof hd, seed, seed ? seed_row * h : 0, NULL, 0);
    NOTE(id, f, 0);
    return id;
}
static void b_target_release(void* u, u32 s) { (void)u; b_release(s); }
static void b_target_write(void* u, u32 s, u32 x, u32 y, u32 w, u32 h, const void* rows, u32 rb)
{
    (void)u; const u32 hd[6] = { s, x, y, w, h, rb };
    rec(REC_TARGET_WRITE, hd, sizeof hd, rows, rb * h, NULL, 0);
}
static u32 b_surface_view(void* u, u32 s, u32 remap, u32 rsx_fmt)
{
    (void)u; const u32 id = ++s_ids;
    /* The crossbar resolved here, as the Vulkan backend's vk_remap does, so
     * the player needs none of the engine: for outputs A, R, G, B, which
     * decoded channel (0..3 = R, G, B, A) or constant each takes. */
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    REC_WORDS(REC_SURFACE_VIEW, id, s, remap, rsx_fmt, sel[0], sel[1], sel[2], sel[3]);
    NOTE(id, 0, s);
    return id;
}
static u32 b_depth_create(void* u, u32 w, u32 h)
{
    (void)u; const u32 id = ++s_ids;
    REC_WORDS(REC_DEPTH_CREATE, id, w, h);
    return id;
}
static void b_depth_release(void* u, u32 d) { (void)u; REC_WORDS(REC_RELEASE, d); }
static u32 b_depth_snapshot(void* u, u32 d, u32 w, u32 h) { (void)u; (void)d; (void)w; (void)h; return 0; }

static u32 b_pipeline_create(void* u, const char* vs, const char* ps, const rsx_be_render_state* rs,
                             const rsx_vertex_layout_plan* layout, u32 stride, rsx_be_format rt_fmt,
                             u32 rt_count)
{
    (void)u; const u32 id = ++s_ids;
    rec_pipeline p;
    memset(&p, 0, sizeof p);
    p.id = id;
    memcpy(p.rs, rs, sizeof p.rs);
    p.layout_count = layout->count;
    p.layout_mask = layout->mask;
    for (u32 i = 0; i < 16; i++) p.layout_attrs[i] = layout->attrs[i];
    p.stride = stride;
    p.rt_fmt = (u32)rt_fmt;
    p.rt_count = rt_count;
    p.vs_bytes = (u32)strlen(vs) + 1;
    p.ps_bytes = (u32)strlen(ps) + 1;
    rec(REC_PIPELINE, &p, sizeof p, vs, p.vs_bytes, ps, p.ps_bytes);
    return id;
}
static void b_pipeline_release(void* u, u32 p) { (void)u; REC_WORDS(REC_RELEASE, p); }

static void b_bind_targets(void* u, const u32* s, u32 n, u32 depth)
{
    (void)u; u32 w[2 + RSX_BE_MAX_COLOR_TARGETS] = { n, depth };
    for (u32 i = 0; i < n && i < RSX_BE_MAX_COLOR_TARGETS; i++) w[2 + i] = s[i];
    rec(REC_BIND_TARGETS, w, sizeof w, NULL, 0, NULL, 0);
}
/* The engine binds the 8 KB vertex constant file only when it changed (backends
 * keep what was bound); the record carries one per draw, as the player reads
 * it. The engine's order per draw is bind_pipeline, [bind_vs_constants],
 * bind_ps_constants: a draw that got no file gets the last one bound, written
 * where the engine would have put it, so the record is the one an engine that
 * binds every draw writes. */
static u8* s_vs_last;
static u32 s_vs_bytes, s_vs_this_draw;
static void b_bind_pipeline(void* u, u32 p) { (void)u; s_vs_this_draw = 0; REC_WORDS(REC_BIND_PIPELINE, p); }
static void b_vs_const(void* u, const void* d, u32 n)
{
    (void)u;
    if (n != s_vs_bytes) { free(s_vs_last); s_vs_last = malloc(n); s_vs_bytes = n; }
    memcpy(s_vs_last, d, n);
    s_vs_this_draw = 1;
    rec(REC_VS_CONST, d, n, NULL, 0, NULL, 0);
}
static void b_ps_const(void* u, const void* d, u32 n)
{
    (void)u;
    if (!s_vs_this_draw && s_vs_last) rec(REC_VS_CONST, s_vs_last, s_vs_bytes, NULL, 0, NULL, 0);
    s_vs_this_draw = 1;
    rec(REC_PS_CONST, d, n, NULL, 0, NULL, 0);
}

static void put_samplers(u32 op, const u32* t, const rsx_be_sampler_desc* s, u32 mask, u32 units)
{
    rec_textures r;
    memset(&r, 0, sizeof r);
    r.mask = mask;
    for (u32 i = 0; i < units; i++) {
        if (!(mask >> i & 1u)) continue;
        r.unit[i].handle = t[i];
        r.unit[i].min_linear = s[i].min_linear; r.unit[i].mag_linear = s[i].mag_linear;
        r.unit[i].mip_linear = s[i].mip_linear; r.unit[i].mip_present = s[i].mip_present;
        r.unit[i].wrap_s = s[i].wrap_s; r.unit[i].wrap_t = s[i].wrap_t; r.unit[i].wrap_r = s[i].wrap_r;
        r.unit[i].border = s[i].border;
        r.unit[i].min_lod = s[i].min_lod; r.unit[i].max_lod = s[i].max_lod;
        r.unit[i].lod_bias = s[i].lod_bias;
    }
    rec(op, &r, sizeof r, NULL, 0, NULL, 0);
}
static void b_bind_textures(void* u, const u32* t, const rsx_be_sampler_desc* s, u32 mask)
{ (void)u; put_samplers(REC_BIND_TEXTURES, t, s, mask, RSX_BE_MAX_TEXTURES); }
static void b_bind_vtextures(void* u, const u32* t, const rsx_be_sampler_desc* s, u32 mask)
{ (void)u; if (mask) put_samplers(REC_BIND_VTEXTURES, t, s, mask, RSX_BE_MAX_VERTEX_TEXTURES); }

static void b_viewport(void* u, float x, float y, float w, float h)
{ (void)u; const float f[4] = { x, y, w, h }; rec(REC_VIEWPORT, f, sizeof f, NULL, 0, NULL, 0); }
static void b_scissor(void* u, u32 x, u32 y, u32 w, u32 h) { (void)u; REC_WORDS(REC_SCISSOR, x, y, w, h); }
static void b_stencil_ref(void* u, u32 r) { (void)u; REC_WORDS(REC_STENCIL_REF, r); }
static void b_depth_bounds(void* u, float lo, float hi)
{ (void)u; const float f[2] = { lo, hi }; rec(REC_DEPTH_BOUNDS, f, sizeof f, NULL, 0, NULL, 0); }
static void b_blend_const(void* u, const float k[4]) { (void)u; rec(REC_BLEND_CONST, k, 16, NULL, 0, NULL, 0); }
static void b_depth_bias(void* u, float slope, float units, u32 bits)
{
    (void)u; u32 w[3]; memcpy(&w[0], &slope, 4); memcpy(&w[1], &units, 4); w[2] = bits;
    rec(REC_DEPTH_BIAS, w, sizeof w, NULL, 0, NULL, 0);
}
static void b_draw(void* u, rsx_topology topo, const void* v, u32 nv, u32 stride, const u32* idx, u32 ni)
{
    (void)u; const u32 hd[4] = { (u32)topo, nv, stride, idx ? ni : 0 };
    rec(REC_DRAW, hd, sizeof hd, v, nv * stride, idx, idx ? ni * 4u : 0);
}
static int b_geometry_tag(void* u, u64 tag) { (void)u; (void)tag; return 0; }

static void b_clear_color(void* u, u32 s, const float c[4])
{ (void)u; rec(REC_CLEAR_COLOR, &s, 4, c, 16, NULL, 0); }
static void b_clear_ds(void* u, u32 d, u32 flags, float z, u8 st)
{
    (void)u; u32 w[4] = { d, flags, 0, st }; memcpy(&w[2], &z, 4);
    rec(REC_CLEAR_DS, w, sizeof w, NULL, 0, NULL, 0);
}
static void b_clear_color_rect(void* u, u32 s, const float c[4], u32 x, u32 y, u32 w, u32 h)
{ (void)u; const u32 r[4] = { x, y, w, h }; rec(REC_CLEAR_COLOR_RECT, &s, 4, c, 16, r, sizeof r); }
static void b_clear_ds_rect(void* u, u32 d, u32 flags, float z, u8 st, u32 x, u32 y, u32 w, u32 h)
{
    (void)u; u32 r[8] = { d, flags, 0, st, x, y, w, h }; memcpy(&r[2], &z, 4);
    rec(REC_CLEAR_DS_RECT, r, sizeof r, NULL, 0, NULL, 0);
}
static void b_present(void* u, u32 s) { (void)u; REC_WORDS(REC_PRESENT, s); }
static void b_readback(void* u, u32 s, u32 x, u32 y, u32 w, u32 h, void* out, u32 pitch)
{
    (void)u; (void)s; (void)x; (void)y;
    fprintf(stderr, "fury_record: readback %ux%u asked for; recorded as zeros\n", w, h);
    for (u32 r = 0; r < h; r++) memset((u8*)out + (size_t)r * pitch, 0, (size_t)w * 4u);
}
static u32 b_color_snapshot(void* u, u32 s)
{ (void)u; const u32 id = ++s_ids; REC_WORDS(REC_COLOR_SNAPSHOT, id, s); return id; }
static int b_copy_target(void* u, u32 t, u32 mip, u32 s, u32 w, u32 h)
{ (void)u; REC_WORDS(REC_COPY_TARGET, t, mip, s, w, h); return 1; }

/* sRGB views are cached per handle, as the backend caches them, and forgotten
 * with it. As vk_srgb_twin: only R8G8B8A8 and DXT1..5 have an sRGB form;
 * anything else answers 0 and the engine samples it undecoded. */
static struct { u32 handle, view; } s_srgb[256];
static u32 s_nsrgb;
static u32 b_srgb_view(void* u, u32 h)
{
    (void)u;
    for (u32 i = 0; i < s_nsrgb; i++) {
        if (s_srgb[i].view == h) return h;
        if (s_srgb[i].handle == h) return s_srgb[i].view;
    }
    const u32 base = h < MAX_IDS && s_owner[h] ? s_owner[h] : h;
    const u32 f = base < MAX_IDS ? s_fmt[base] : 0;
    if (f != RSX_BE_FMT_R8G8B8A8 && f != RSX_BE_FMT_BC1 && f != RSX_BE_FMT_BC2 && f != RSX_BE_FMT_BC3) return 0;
    const u32 id = ++s_ids;
    REC_WORDS(REC_SRGB_VIEW, id, h);
    if (s_nsrgb < 256) s_srgb[s_nsrgb++] = (typeof(s_srgb[0])){ h, id };
    return id;
}
static void b_release(u32 id)
{
    for (u32 i = 0; i < s_nsrgb; i++)
        if (s_srgb[i].handle == id || s_srgb[i].view == id) s_srgb[i--] = s_srgb[--s_nsrgb];
    REC_WORDS(REC_RELEASE, id);
}

/* Antialiased targets multisampled, as the port's Vulkan backend draws them. */
static int b_multisample_targets(void* u) { (void)u; return 1; }
static void b_sample_grid(void* u, u32 sx, u32 sy, u32 aa) { (void)u; REC_WORDS(REC_SAMPLE_GRID, sx, sy, aa); }

static rsx_draw_backend s_be = {
    .init = b_init, .shutdown = b_shutdown, .submit_and_wait = b_submit,
    .texture_create = b_texture_create, .texture_upload = b_texture_upload,
    .texture_release = b_texture_release,
    .color_target_create = b_target_create, .color_target_release = b_target_release,
    .color_target_write = b_target_write, .surface_view = b_surface_view,
    .depth_target_create = b_depth_create, .depth_target_release = b_depth_release,
    .depth_snapshot = b_depth_snapshot,
    .pipeline_create = b_pipeline_create, .pipeline_release = b_pipeline_release,
    .bind_targets = b_bind_targets, .bind_pipeline = b_bind_pipeline,
    .bind_vs_constants = b_vs_const, .bind_ps_constants = b_ps_const,
    .bind_textures = b_bind_textures, .bind_vertex_textures = b_bind_vtextures,
    .set_viewport = b_viewport, .set_scissor = b_scissor, .set_stencil_ref = b_stencil_ref,
    .set_depth_bounds = b_depth_bounds, .set_blend_constants = b_blend_const,
    .set_depth_bias = b_depth_bias, .draw = b_draw, .geometry_tag = b_geometry_tag,
    .clear_color = b_clear_color, .clear_depth_stencil = b_clear_ds,
    .present = b_present, .readback = b_readback,
    .color_snapshot = b_color_snapshot, .texture_copy_target = b_copy_target,
    .texture_upload_ordered = 1, .srgb_view = b_srgb_view,
    .multisample_targets = b_multisample_targets, .set_sample_grid = b_sample_grid,
    .clear_color_rect = b_clear_color_rect, .clear_depth_stencil_rect = b_clear_ds_rect,
};

static u32 s_only, s_begun, s_draws;

static int feed(u32 m, u32 v, void* user)
{
    (void)user;
    const u32 r = m & 0x1FFCu;
    if (r == 0x1808u && v) s_begun++;                                              /* SET_BEGIN_END begin */
    if (s_only) {
        /* Draw `only` alone: its BEGIN..END and the clears just before it. */
        const int geometry = r == 0x1808u || r == 0x1814u || r == 0x1818u || r == 0x1824u;
        if (geometry && s_begun != s_only) return 0;
        if (r == 0x1D94u && s_begun + 1 != s_only) return 0;                       /* CLEAR_SURFACE */
    }
    if (r == 0x1808u && v == 0) { REC_WORDS(REC_MARK, s_begun); s_draws++; }      /* SET_BEGIN_END end */
    rsx_draw_engine_method(m, v);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc != 3 && !(argc == 5 && !strcmp(argv[3], "--only"))) {
        fprintf(stderr, "usage: fury_record <capture.stream> <out frame.rec> [--only N]\n");
        return 2;
    }
    s_only = argc == 5 ? (u32)atoi(argv[4]) : 0;
    capture cap;
    if (capture_open(&cap, argv[1])) return 1;

    s_out = fopen(argv[2], "wb");
    if (!s_out) { perror(argv[2]); return 1; }
    fwrite("FREC", 1, 4, s_out);
    { const u32 v = FREC_VERSION; fwrite(&v, 4, 1, s_out); }

    rsx_draw_engine_set_backend(&s_be);
    rsx_draw_engine_set_guest_memory(guest_ptr, NULL);
    if (rsx_draw_engine_init(1280, 720)) { fprintf(stderr, "engine init failed\n"); return 1; }
    if (capture_run(&cap, feed, NULL)) { fprintf(stderr, "%s: short stream\n", argv[1]); return 1; }
    rsx_draw_engine_shutdown();
    fclose(s_out);
    fprintf(stderr, "fury_record: %u commands, %u draws; ignored methods by subchannel:", cap.ncmds, s_draws);
    for (u32 i = 0; i < 8; i++) if (cap.other[i]) fprintf(stderr, " %u:%u", i, cap.other[i]);
    fprintf(stderr, "\n");
    return 0;
}
