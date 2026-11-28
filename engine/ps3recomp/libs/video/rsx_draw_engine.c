/*
 * ps3recomp - platform-neutral RSX draw engine (see rsx_draw_engine.h)
 *
 * The orchestration carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has shipped on. Line numbers in the comments
 * below are that file's, so the two can be read side by side; the file itself
 * is vendored and stays exactly as it is.
 *
 * What is deliberately left out, because it is not renderer behaviour a title
 * needs: the shader disk cache, movie mode and its compositor, the a010
 * probe, and every YZ_PERF_PROFILE block.
 */
#include "rsx_draw_engine.h"
#include "rsx_caption_msaa.h"

#include "rsx_fp_decompiler.h"
#include "rsx_primitives.h"
#include "rsx_restart_cuts.h"
#include "rsx_vertex_formats.h"
#include "rsx_vp_decompiler.h"
#include "rsx_vs_const_blocks.h"
#include "rsx_wc_protect.h"
#include "../../runtime/memory/vm_write_watch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "ps3emu/log_first.h"
#include "ps3emu/ps3_trace.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>      /* TEMP diagnostic: RSX_ENGINE_FETCH_SLOW's page-fault counts */
#endif

/* Guest memory and the RSX offset resolvers, declared the way every backend
 * that reads guest data declares them (rsx_vertex_fetch.h). */
extern u8* vm_base;
u32 cellGcmResolveLocated(int local, u32 offset);
/* cellGcmSys.c: the display buffers registered before the engine came up. */
void cellGcm_replay_display_buffers_to_engine(void);
/* Non-zero only when the offset's page is in the IO table, so a caller can
 * tell IO-mapped main memory from "assume VRAM". */
u32 cellGcmResolveIO(u32 offset);
/* The guest VM's OOB guard: the size a host backed, or 0 for "the whole 32-bit
 * space is backed and no check is needed" (runtime/memory/vm.h). */
extern u32 ppu_vm_size;

/* ------------------------------------------------------------------------- */

#define ENG_MAX_SURFACES   64
#define ENG_MAX_ZDEPTHS    64
#define ENG_MAX_TEXTURES   RSX_DRAW_ENGINE_TEXTURE_CACHE
#define ENG_MAX_VTEXTURES  64
#define ENG_MAX_PIPELINES  8192
#define ENG_PIPELINE_INDEX 16384u        /* open-addressed key index, 2x the table */
#define ENG_VP_MEMO        64
#define ENG_FP_MEMO        128
#define ENG_BATCHES_INIT   256       /* first allocation; the lists grow */
#define ENG_VERT_STRIDE    (RSX_DSP_NUM_VERTEX_ATTR * 16u)
#define ENG_INVALID        0xFFFFFFFFu
/* Guest textures larger than this are a misdecoded register, not an image;
 * rsx_live_draw.c rejects the same 4096 bound (2033). */
#define ENG_MAX_TEX_DIM    4096u
/* A surface declaration beyond this is a guest pointer read as clip
 * dimensions. rsx_live_draw.c's surface-guard (2625) preserves the existing
 * target rather than destroying a live one. */
#define ENG_MAX_SURFACE_DIM 8192u

#define ENG_VP_CB_BYTES    ((RSX_DSP_NUM_CONSTANTS + 2) * 16u)
#define ENG_FP_MAX_BYTES   0x10000u

#define M_ALPHA_TEST_ENABLE   0x0304
#define M_ALPHA_FUNC          0x0308
#define M_ALPHA_REF           0x030C
#define M_BLEND_ENABLE        0x0310
#define M_BLEND_SFACTOR       0x0314
#define M_BLEND_DFACTOR       0x0318
#define M_BLEND_EQUATION      0x0320
#define M_COLOR_MASK          0x0324
#define M_STENCIL_TEST_ENABLE 0x0328
#define M_STENCIL_MASK        0x032C
#define M_STENCIL_FUNC        0x0330
#define M_STENCIL_FUNC_REF    0x0334
#define M_STENCIL_FUNC_MASK   0x0338
#define M_STENCIL_OP_FAIL     0x033C
#define M_STENCIL_OP_ZFAIL    0x0340
#define M_STENCIL_OP_ZPASS    0x0344
#define M_TWO_SIDED_STENCIL   0x0348
#define M_BACK_STENCIL_FUNC   0x0350
#define M_BACK_STENCIL_OP_FAIL  0x035C
#define M_BACK_STENCIL_OP_ZFAIL 0x0360
#define M_BACK_STENCIL_OP_ZPASS 0x0364
#define M_BLEND_COLOR         0x031C
#define M_BLEND_COLOR2        0x037C
#define M_DEPTH_BOUNDS_ENABLE 0x0380
#define M_DEPTH_BOUNDS_MIN    0x0384
#define M_DEPTH_BOUNDS_MAX    0x0388
#define M_ANTI_ALIASING_CONTROL 0x1D7C
#define M_SCISSOR_HORIZONTAL  0x08C0
#define M_SCISSOR_VERTICAL    0x08C4
#define M_DEPTH_FUNC          0x0A6C
#define M_DEPTH_WRITE         0x0A70
#define M_DEPTH_TEST_ENABLE   0x0A74
#define M_ZSTENCIL_CLEAR      0x1D8C
#define M_POLY_OFFSET_POINT   0x0A60
#define M_POLY_OFFSET_LINE    0x0A64
#define M_POLY_OFFSET_FILL    0x0A68
#define M_POLY_OFFSET_FACTOR  0x0A78
#define M_POLY_OFFSET_BIAS    0x0A7C

/* ---- module state -------------------------------------------------------- */

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 pitch;              /* guest bytes per row, from SET_SURFACE_PITCH */
    u32 aa_grid;            /* samples per pixel, aa_sx | aa_sy << 8          */
    rsx_be_format fmt;
    u32 handle;
    u32 feedback;          /* last immutable own-target copy, engine-owned */
    u32 mip_chain;          /* texture of a chain rendered from here down, engine-owned */
    u64 mip_shape;          /* its format, crossbar, size and levels */
    u64 mip_key;            /* its levels' surfaces and their colour serials */
    u64 color_serial;       /* g.write_serial of the last colour write, or 0 */
    int guest_dirty;        /* rendered since guest memory last got a copy   */
    u32 last_use;           /* g.frames when last bound, sampled or presented */
} eng_surface;


typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 handle;
    u32 snapshot;          /* sampleable copy, or 0                        */
    u32 snap_w, snap_h;    /* the region that copy holds                    */
    int cleared;
    int had_write;
    int snapshot_valid;
    u64 depth_serial;      /* g.write_serial of the last depth write or clear */
    int guest_dirty;       /* written since guest memory last got a copy     */
    u32 zfmt, pitch;       /* SURFACE_FORMAT depth field and zeta pitch then */
    u32 used_w, used_h;    /* the clip that write went through              */
    u32 conv;              /* depth_as_color of the depth at conv_serial, or 0 */
    u32 conv_w, conv_h, conv_fmt;
    u64 conv_serial;
    u32 last_use;          /* g.frames when last bound or sampled             */
    u32 ext_w, ext_h;      /* the largest clip it was bound with: past it,
                            * nothing was drawn or cleared (eng_clear_rect) */

} eng_zdepth;

typedef struct {
    u32 location, offset, format, width, height, pitch, remap, cubemap;
    u32 handle;
    u64 content_hash;
    u64 sparse_hash;            /* eng_texture_sparse_hash, the per-frame check */
    u32 last_full_frame;        /* g.frames of the last full content hash */
    u32 ww_seq;                 /* vm_ww_check sequence of the last check */
    u32 last_hash_frame;
    u64 last_use_serial;
    u32 depth;                  /* slices of a 3D texture, else 1 */
    u32 levels;                 /* SET_TEXTURE_FORMAT mipmap count it was built with */
    int rewritten;              /* guest bytes rewritten by the engine itself */
    int hash_unknown;           /* content_hash is ~ the last one: uploaded after such a rewrite */
    u32 span, span_levels;      /* eng_texture_span for span_levels mipmaps */
} eng_texture;

typedef struct {
    u64 key;
    u32 handle;
    u8 fixed;
    u16 tex_used;           /* units the pixel program samples */
    u16 srgb_units;         /* of those, bound through rsx_draw_backend.srgb_view */
    u64 fp_hash;            /* eng_fp_debug_hash of the guest fragment program */
} eng_pipeline;

typedef rsx_vertex_id_run eng_batch;   /* first, count */

/* What every draw derives from its programs, remembered with the exact bytes
 * it came from: a vertex program at a start slot (current while the
 * dispatcher's vp_gen is, else when its bytes still match after an upload),
 * a fragment program at a guest address (when its bytes still match;
 * identical bytes are an identical size, the end bit being among them). */
typedef struct {
    int valid;
    u32 start, gen, instrs;
    int branch_bits_used;
    u32 input_mask;               /* rsx_vp_analyze_inputs, 0xFFFF when unsure */
    u64 hash;                     /* eng_fnv1a of the bytes, from the offset basis */
    u64 sig[3];                   /* its first, middle and last 8 bytes: a filter before the compare */
} eng_vp_memo;                    /* its bytes: s_vp_copy, apart, so a scan stays in two pages */

typedef struct {
    const u8* uc;                 /* guest pointer of its first instruction */
    u32 size;
    u32 sampled;                  /* rsx_fp_texture_units */
    u32 gamma_units, expand_units;   /* units that would take gamma / sign expansion */
    u64 hash;                     /* rsx_fp_scan's structural identity */
    int consts_ok;
    rsx_fp_constant_block* consts;
    u8* copy;
    u32 copy_cap;
    u64 head;                     /* its first 8 bytes: a filter before eng_fp_refresh */
    u16* coff;                    /* rsx_fp_constant_offsets, consts->count of them */
    u32 coff_cap;
    int coff_ok;
} eng_fp_memo;

typedef struct {
    u32 location, offset, pitch, width, height;
    int valid;
} eng_display_buffer;

static struct {
    const rsx_draw_backend* be;
    int ready;
    int default_on;
    u32 width, height;

    rsx_dispatch rsx;

    eng_surface surfaces[ENG_MAX_SURFACES];
    u32 n_surfaces;
    eng_zdepth zdepths[ENG_MAX_ZDEPTHS];
    u32 n_zdepths;
    eng_texture textures[ENG_MAX_TEXTURES];
    u32 n_textures;
    eng_pipeline pipelines[ENG_MAX_PIPELINES];
    u32 n_pipelines;
    u32 surf_gen;       /* bumped when a colour or depth target is created or replaced */
    u16 pipeline_index[ENG_PIPELINE_INDEX];   /* pipelines[] slot + 1, 0 = empty */
    eng_vp_memo vp_memo[ENG_VP_MEMO];
    u32 vp_memo_next;
    eng_fp_memo fp_memo[ENG_FP_MEMO];
    u32 fp_memo_next;
    eng_display_buffer display_buffers[8];

    u32 frames;
    u64 texture_use_serial;
    u32 guest_draws;
    u32 last_guest_draws;
    u32 draws;              /* every draw handed to the backend, this frame */
    u32 last_draws;
    u32 last_present_surface;
    u32 last_flip_buffer;
    u64 write_serial;       /* orders colour and depth writes to one address */

    /* staging: decoded texture levels, the constant blocks, the index list */
    u8* tex_staging;
    u32 tex_staging_cap;
    u8* vp_cb;
    u32 vp_cb_gen;      /* rsx.const_gen vp_cb was bound at */
    int vp_cb_bound;    /* the backend holds vp_cb (skip an unchanged rebind) */
    u8* fp_cb;
    u32 fp_cb_cap;
    u32* indices;
    u32 index_cap;

    rsx_fp_constant_block fp_constants;
} g;

/* The decompilers' HLSL. The VP decompiler builds bodies up to 192 KB. */
static char s_vs_hlsl[256 * 1024];
static char s_ps_hlsl[256 * 1024];

/* The draw accumulator: one BEGIN_END group's batches, references and cuts. */
static struct {
    eng_batch* arr;
    u32 n_arr, cap_arr;
    eng_batch* idx;
    u32 n_idx, cap_idx;
    u32 n_packets;

    rsx_vertex_ref* refs;
    u32 n_refs, cap_refs, n_source_refs;
    int refs_remapped;
    rsx_vertex_remap ref_remap;

    u32* cuts;
    u32 n_cuts, cap_cuts;

    u8* verts;
    u64 verts_cap;
    u32 n_verts;

    /* Canonical ATTR0..15 float4 snapshots for register-based vertices.
     * Bounded separately from compact GPU staging; never fetch stale arrays. */
    float (*immediate)[RSX_DSP_NUM_VERTEX_ATTR][4];
    u32 n_immediate, cap_immediate;

    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_plan fetch_plan;
    int fetch_ok;
    u64 geo_gen;        /* nonzero: the vertex cache fill this draw reuses */

    /* INLINE_ARRAY stream for this group, when the vertices came down the
     * FIFO rather than from a vertex array. */
    const u8* inl;
    u32 inl_bytes;
    u32 inline_dropped_at_begin;

    /* Shader-side fetch (RSX_ENGINE_SHADER_FETCH): the source bytes, and each
     * reference's vertex index less the lowest. */
    int want_sf, shader_fetch;
    rsx_vertex_shader_fetch sf;
    u32* sf_occ;
    u32 sf_occ_cap;
} dc;

/* ---- guest memory -------------------------------------------------------- */

/* rsx_dsp_* locations are RSX_LOCATION_LOCAL = 0 / _MAIN = 1;
 * cellGcmResolveLocated's argument is the opposite sense (1 = local), and
 * getting that backwards resolves every VRAM object through the IO table. */
static rsx_vertex_guest_ptr_fn s_guest_reader;
static void* s_guest_user;

void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user)
{
    s_guest_reader = reader;
    s_guest_user = user;
}

/* ---- Write Color Buffers as RPCS3 has it (PS3RECOMP_ENG_WRITE_COLOR=2) ----
 * Every colour target the GPU draws into has its guest bytes protected (no
 * access) until something touches them. A guest access faults: the handler
 * takes the engine lock, stores that target into guest memory (one GPU wait)
 * and unprotects it; the access then proceeds and sees what was rendered. A
 * write also marks the target `newer`: guest memory now holds the truth, so
 * a texture at its address samples memory, and binding it as a target again
 * first loads memory into it (RPCS3 discards the section). The engine's own
 * guest accesses go through eng_guest_ptr, which stores and unprotects any
 * target they overlap first, so the engine thread never faults. RPCS3:
 * VKGSRender.cpp lock_memory_region / on_access_violation. Windows only;
 * elsewhere 2 stores every target at each fence. */
static int s_write_color;
static int s_wc_lazy;                   /* 2, and the platform can trap */
static struct {
    volatile uintptr_t lo, hi;          /* protected host pages, 0 when none */
    int locked;
    int newer;                          /* guest wrote it while protected */
    u32 epoch;                          /* each lock and unlock */
} s_wc[ENG_MAX_SURFACES];
static volatile long s_wc_count;
static u64 s_wc_mask;                   /* bit j: s_wc[j].locked */
/* Locked ranges over each 64 KB of host addresses (the address bits above
 * 16, folded to 16 bits): added at lock and taken off at unlock over the
 * range stored then. A read whose chunks all count zero meets no locked
 * target. At most ENG_MAX_SURFACES ranges, each counted once per chunk. */
static u8 s_wc_chunk[65536];
static void eng_wc_count(uintptr_t lo, uintptr_t hi, int add)
{
    const uintptr_t a = lo >> 16, b = (hi - 1u) >> 16;
    for (uintptr_t c = a; c <= b && c - a < 65536u; c++)
        s_wc_chunk[c & 0xFFFFu] += add ? 1 : (u8)-1;
}
_Static_assert(ENG_MAX_SURFACES <= 64, "s_wc_mask holds a bit per surface slot");
static void eng_wc_prepare(uintptr_t p, u32 bytes);
static void eng_wc_lock(u32 slot);
static void eng_wc_unlock(u32 slot);
static void eng_wc_reload(u32 slot);
#ifndef _WIN32
#define InterlockedIncrement(p) (++*(p))
#define InterlockedDecrement(p) (--*(p))
#endif

#ifdef _WIN32
static CRITICAL_SECTION s_eng_cs;
static int s_eng_cs_up;
/* Threads at ENG_LOCK that do not have it yet: the walker, which may keep the
 * lock over a series of runs (rsx_draw_engine_run_release), lets go for them. */
static volatile LONG s_eng_want;
#define ENG_LOCK()   do { if (s_eng_cs_up) { InterlockedIncrement(&s_eng_want); EnterCriticalSection(&s_eng_cs); \
                                             InterlockedDecrement(&s_eng_want); } } while (0)
#define ENG_UNLOCK() do { if (s_eng_cs_up) LeaveCriticalSection(&s_eng_cs); } while (0)
#else
#define ENG_LOCK()   do { } while (0)
#define ENG_UNLOCK() do { } while (0)
#endif

static const u8* eng_guest_ptr_raw(u32 location, u32 offset, u32 min_bytes)
{
    if (!min_bytes || min_bytes > (256u << 20)) return NULL;
    if (s_guest_reader) return s_guest_reader(s_guest_user, location, offset, min_bytes);
    if (!vm_base) return NULL;
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea) return NULL;
    if (ppu_vm_size && (u64)ea + min_bytes > ppu_vm_size) return NULL;
    return vm_base + ea;
}

static const u8* eng_guest_ptr(void* user, u32 location, u32 offset,
                               u32 min_bytes)
{
    (void)user;
    const u8* p = eng_guest_ptr_raw(location, offset, min_bytes);
    if (p && s_wc_count) eng_wc_prepare((uintptr_t)p, min_bytes);
    return p;
}

static u64 eng_fnv1a(const void* data, u32 n, u64 hash)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { hash ^= p[i]; hash *= 1099511628211ull; }
    return hash;
}

/* RSX_ENGINE_FRAME_STATS=<file>: one CSV line per presented frame, for
 * finding which frames are slow and where the host time went: the wall time
 * since the previous present, the draws, the time in the engine's draw
 * handling split into its stages (vertex fetch, pipeline lookup, texture
 * resolve, state and binds, the backend's draw), the waits a guest read of
 * GPU output forced, readback and texture upload volume, pipelines built,
 * and the backend's queue submissions and time blocked on the GPU by cause
 * (when it reports them, rsx_draw_backend.frame_stats), and the wall time
 * at the present (t_ms, UTC milliseconds, to line frames up with a log or a
 * benchmark's marks). Flushed every frame, so a killed run keeps its lines. */
enum { FS_FETCH, FS_PIPELINE, FS_TEXTURES, FS_STATE, FS_STAGES };
static struct {
    int on;                 /* -1 undecided */
    FILE* f;
    u64 last_us;
    u64 draw_us, be_draw_us;
    u64 stage_us[FS_STAGES];
    u32 syncs, readbacks, uploads, pipelines;
    u64 readback_bytes, upload_bytes;
} s_fs = { .on = -1 };

static u64 eng_now_us(void)
{
    struct timespec ts;
#if defined(_WIN32)
    timespec_get(&ts, TIME_UTC);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (u64)ts.tv_sec * 1000000u + (u64)ts.tv_nsec / 1000u;
}

/* The in-run A/B gate of the removal diagnostics that take it (RSX_ENGINE_SKIP_IDX here,
 * PS3RECOMP_EG_DIAG in spu_eg_diag.c): they act while it is nonzero. A port that alternates
 * its diagnostics (WipEout HD's PORT_DIAG_ALTERNATE) writes it; otherwise it stays 1. */
int g_ps3_diag_gate = 1;

/* RSX_ENGINE_SKIP_IDX=<loc>,<lo>,<hi> (diagnostic; loc 0 local memory, 1 main, offsets hex):
 * every indexed draw whose index array starts in [lo, hi) of that location is dropped before
 * its vertex fetch, while g_ps3_diag_gate is set. With an SPU geometry job's output ring as
 * the range, the walker's share of those draws, the jobs left as they are.
 * RSX_ENGINE_FRAME_GEOM=<file>: one CSV line per presented frame: draws, vertices fetched,
 * source references (indices or array elements), the indexed draws in the RSX_ENGINE_SKIP_IDX
 * range and those dropped, and t_ms (as RSX_ENGINE_FRAME_STATS). */
static struct { int on; u32 loc, lo, hi; } s_skidx = { -1, 0, 0, 0 };
static struct { int on; FILE* f; u32 ring, skipped; u64 verts, refs; } s_fg = { -1, NULL, 0, 0, 0, 0 };
static void eng_skidx_init(void)
{
    const char* e = getenv("RSX_ENGINE_SKIP_IDX");
    s_skidx.on = e && sscanf(e, "%u,%x,%x", &s_skidx.loc, &s_skidx.lo, &s_skidx.hi) == 3 && s_skidx.hi > s_skidx.lo;
    if (s_skidx.on)
        fprintf(stderr, "[rsx engine] RSX_ENGINE_SKIP_IDX: indexed draws with indices in %s 0x%08X..0x%08X dropped\n",
                s_skidx.loc ? "main" : "local", s_skidx.lo, s_skidx.hi);
    const char* p = getenv("RSX_ENGINE_FRAME_GEOM");
    s_fg.f = (p && *p) ? fopen(p, "w") : NULL;
    if (s_fg.f) fputs("frame,draws,verts,refs,ring_draws,skipped,t_ms\n", s_fg.f);
    s_fg.on = s_fg.f != NULL;
}

/* RSX_ENGINE_ADDR_LOG=<lo>,<hi> (hex local-memory offsets): the first use of
 * each colour target and each sampled texture at an offset in [lo, hi), with
 * the frame, size and format. For telling what occupies a region of VRAM
 * when a heap layout differs from another run's. */
static u32 s_addr_lo, s_addr_hi;
static int eng_addr_log_on(void)
{
    static int init;
    if (!init) {
        init = 1;
        const char* e = getenv("RSX_ENGINE_ADDR_LOG");
        if (!e || sscanf(e, "%x,%x", &s_addr_lo, &s_addr_hi) != 2) s_addr_hi = 0;
    }
    return s_addr_hi != 0;
}
static void eng_addr_log(const char* kind, u32 location, u32 offset, u32 w, u32 h, u32 fmt)
{
    static u32 n, seen[512];
    if (!eng_addr_log_on()) return;
    const u32 lo = s_addr_lo, hi = s_addr_hi;
    if (location != 0 || offset < lo || offset >= hi) return;
    const u32 key = offset ^ (kind[0] == 't' ? 0x80000000u : 0u);
    for (u32 i = 0; i < n; i++) if (seen[i] == key) return;
    if (n < 512) seen[n++] = key;
    fprintf(stderr, "[addr] frame %u %s 0x%08X %ux%u fmt 0x%02X\n", g.frames, kind, offset, w, h, fmt);
}

/* RSX_ENGINE_MEMDUMP=<file>,<frame>,<lo>,<hi> (frame decimal, offsets hex):
 * local memory [lo, hi) as the guest holds it, written once when that frame
 * is presented. For identifying what a VRAM region held. */
static const u8* eng_guest_ptr_raw(u32 location, u32 offset, u32 min_bytes);
static void eng_memdump(void)
{
    static int done;
    if (done) return;
    const char* e = getenv("RSX_ENGINE_MEMDUMP");
    char path[512]; u32 frame, lo, hi;
    const char* c = e ? strchr(e, ',') : NULL;
    if (!c || (size_t)(c - e) >= sizeof path || sscanf(c + 1, "%u,%x,%x", &frame, &lo, &hi) != 3 || hi <= lo) { done = 1; return; }
    if (g.frames != frame) return;
    done = 1;
    memcpy(path, e, (size_t)(c - e)); path[c - e] = 0;
    const u8* src = eng_guest_ptr_raw(RSX_LOCATION_LOCAL, lo, hi - lo);
    FILE* f = src ? fopen(path, "wb") : NULL;
    /* Page by page: pages the guest never touched are not committed in the
     * host reservation and read as zero here. */
    static const u8 zero[4096];
    for (u32 o = 0; f && o < hi - lo; o += 4096) {
        const u32 n = hi - lo - o < 4096 ? hi - lo - o : 4096;
        int readable = 1;
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION mbi;
        readable = VirtualQuery(src + o, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT;
#endif
        fwrite(readable ? src + o : zero, 1, n, f);
    }
    if (f) fclose(f);
    fprintf(stderr, "[memdump] frame %u local 0x%08X..0x%08X -> %s%s\n", frame, lo, hi, path, f ? "" : " (failed)");
}

/* RSX_ENGINE_RPCS3_MS_SAMPLING=1: units sampling an antialiased target read
 * it the way RPCS3 does (RSXFragmentTextureMSAAOpsInternal.glsl,
 * sampleTexture2DMS: its own filter over the sample grid from floor(uv *
 * size), no half-texel centre), instead of plain bilinear as RSX does. Only
 * for comparing later passes with RPCS3 captures: with it the inputs match. */
static int eng_rpcs3_ms_sampling(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_ENGINE_RPCS3_MS_SAMPLING"); on = e && e[0] == '1'; }
    return on;
}

static int eng_apply_rpcs3_ms_sampling(char* hlsl, u32 size, u32 mask, u32 mag_linear, const u32 dims[16])
{
    static const char dsw[] =
    "float3 _rpcs3_dsw(float c, float st, float act) {\n"
    "    float nxt = c + act; float ncs = floor(c / st) * st + st; float ncs1 = ncs + st;\n"
    "    float2 w = float2(min(ncs1, nxt) - ncs, max(ncs1, nxt) - ncs1) / act;\n"
    "    return float3(1.0 - (w.x + w.y), w.x, w.y);\n"
    "}\n"
    "\n"
        ;
    static const char tmpl[] =
    "float4 _rpcs3_ms_loadU(int2 b, int2 c) { return rsx_tex[U].SampleLevel(rsx_samp[U], (float2(clamp(c, int2(0, 0), b)) + 0.5) / float2(b + 1), 0.0); }\n"
    "float4 _rpcs3_ms_sampleU(uint mag_linear, float2 uv) {\n"
    "    uint W = WU, H = HU;\n"
    "    float2 sz = float2(W, H); int2 b = int2(W, H) - 1; int2 ic = int2(uv * sz);\n"
    "    float4 s0 = _rpcs3_ms_loadU(b, ic);\n"
    "    if (!mag_linear) return s0;\n"
    "    float2 st = 1.0 / sz; float2 act = float2(ddx(uv.x), ddy(uv.y));\n"
    "    bool2 nf = abs(st - act) < 0.000001;\n"
    "    if (nf.x && nf.y) return s0;\n"
    "    float4 a = s0, bb = s0;\n"
    "    float4 s2 = _rpcs3_ms_loadU(b, ic + int2(0, 1));\n"
    "    if (nf.x) { a = s0; bb = s2; }\n"
    "    else {\n"
    "        float4 s1 = _rpcs3_ms_loadU(b, ic + int2(1, 0)), s3 = _rpcs3_ms_loadU(b, ic + int2(1, 1));\n"
    "        if (act.x > st.x) {\n"
    "            float3 w = _rpcs3_dsw(uv.x, st.x, act.x);\n"
    "            a = s0 * w.x + s1 * w.y + _rpcs3_ms_loadU(b, ic + int2(2, 0)) * w.z;\n"
    "            if (!nf.y) bb = s2 * w.x + s3 * w.y + _rpcs3_ms_loadU(b, ic + int2(2, 1)) * w.z;\n"
    "        } else if (act.x < st.x) {\n"
    "            float f = frac(uv.x * sz.x); a = lerp(s0, s1, f); bb = lerp(s2, s3, f);\n"
    "        }\n"
    "    }\n"
    "    if (nf.y) return a;\n"
    "    if (act.y > st.y) { float3 w = _rpcs3_dsw(uv.y, st.y, act.y); return a * w.x + bb * (w.y + w.z); }\n"
    "    if (act.y < st.y) return lerp(a, bb, frac(uv.y * sz.y));\n"
    "    return a;\n"
    "}\n"
        ;
    int n = 0;
    char helper[16384];
    size_t hlen = strlen(dsw);
    memcpy(helper, dsw, hlen + 1);
    for (u32 u = 0; u < 16; u++) {
        if (!((mask >> u) & 1u)) continue;
        char needle[40], repl[48];
        snprintf(needle, sizeof needle, "rsx_tex[%u].Sample(rsx_samp[%u],", u, u);
        snprintf(repl, sizeof repl, "_rpcs3_ms_sample%u(%uu,", u, (mag_linear >> u) & 1u);
        int hits = 0;
        for (char* at; (at = strstr(hlsl, needle)) != NULL; hits++) {
            const size_t nl = strlen(needle), rl = strlen(repl), used = strlen(hlsl);
            if (used + rl - nl + 1 > size) return -1;
            memmove(at + rl, at + nl, used - (size_t)(at - hlsl) - nl + 1);
            memcpy(at, repl, rl);
        }
        if (!hits) continue;
        n += hits;
        /* The template with U -> this unit (as a suffix and an index). */
        for (const char* t = tmpl; *t; t++) {
            if (hlen + 4 >= sizeof helper) return -1;
            if (*t == 'U' && t[-1] == 'W') hlen += (size_t)snprintf(helper + hlen - 1, 8, "%u", dims[u] & 0xFFFFu) - 1;
            else if (*t == 'U' && t[-1] == 'H') hlen += (size_t)snprintf(helper + hlen - 1, 8, "%u", dims[u] >> 16) - 1;
            else if (*t == 'U' && (t[-1] == '[' || t[-1] == 'd' || t[-1] == 'e')) hlen += (size_t)snprintf(helper + hlen, 4, "%u", u);
            else helper[hlen++] = *t;
        }
        helper[hlen] = 0;
    }
    if (!n) return 0;
    /* After the texture declarations: just before main. */
    char* at = strstr(hlsl, " main(");
    while (at && at > hlsl && at[-1] != '\n') at--;
    if (!at) return -1;
    const size_t used = strlen(hlsl);
    if (used + hlen + 1 > size) return -1;
    memmove(at + hlen, at, used - (size_t)(at - hlsl) + 1);
    memcpy(at, helper, hlen);
    return n;
}

/* The backend draws antialiased surfaces multisampled
 * (rsx_draw_backend.multisample_targets), asked once per
 * rsx_draw_engine_set_backend. */
static int s_eng_ms = -1;
static int eng_multisample(void)
{
    if (s_eng_ms < 0)
        s_eng_ms = g.be && g.be->multisample_targets && g.be->set_sample_grid &&
                   g.be->multisample_targets(g.be->user);
    return s_eng_ms;
}

/* RSX_ENGINE_FORCE_MSAA=2, 4 or 8 (off unless set; not what the console does): a scene the guest
 * declares single-sampled (SURFACE_FORMAT antialias CENTER_1) is drawn with 2, 4 or 8 samples, at
 * the positions the backend draws DIAGONAL_CENTERED_2 or SQUARE_*_4 with (8: the backend's
 * standard ones; RSX has no 8x), through set_forced_samples of a backend that draws multisampled.
 * Where the backend says it cannot draw a count (forced_samples_ok), 8 falls back to 4 and 4 to
 * 2, logged once per count asked for. Here and to the guest the targets stay single-sampled;
 * the backend resolves them wherever they are read (rsx_draw_engine.h). What it is for:
 * WipEout HD's 1080p mode, which draws its scene without the 2x MSAA of its 720p mode.
 * A draw is the scene when its zeta is a depth buffer of its own -- Z24S8 with a pitch (the
 * game's post passes name a zeta of pitch 0 at their own address) whose depth target is the
 * display buffer's size -- its clip and colour targets are the display buffer's size, none
 * of them is a display buffer, and none sits at the zeta's address unless the draw leaves it
 * out (eng_alias_dropped: the scene's depth or stencil pass). Shadow, reflection and post
 * targets (other sizes, Z16, pitch-0 zetas) and the display buffers stay as declared.
 * The draw goes to the backend as one into a multisampled target with multisampling on:
 * ANTI_ALIASING_CONTROL with its enable bit and a full sample mask, alpha to coverage and
 * alpha to one as the guest set them, so a cut-out draw gets alpha to coverage as at 720p
 * (WipEout HD clears the enable bit on those at 1080p and sets it at 720p).
 * RSX_ENGINE_FORCE_MSAA_A2C=0 keeps the guest's enable bit: alpha to coverage only where it
 * set both (the single-sample rule, rsx_vk_ms_key.h).
 *
 * The count is a state that changes between frames (off, 2, 4, 8), never within one: a request
 * takes effect at the next frame boundary, after the present (eng_force_ms_frame), and the
 * backend is told then (forced_samples_switch). RSX_ENGINE_FORCE_MSAA_KEY=1 lets the window's
 * key (Vulkan: F9) cycle it off -> 2 -> 4 -> 8 -> off through rsx_draw_engine_force_msaa_key; without
 * it the key does nothing. RSX_ENGINE_FORCE_MSAA_CYCLE (diagnostic, for unattended runs) cycles
 * it the same way: `<n>` every n frames, `<a>,<b>,...` at those frames (one frame: `<a>,`).
 * While any of the three is set every draw is handed its count, 0 included; with none set the
 * hook is never called.
 * Controls for tests/test_engine_force_msaa.c: -DENG_FORCE_MS_CONTROL (never forced),
 * -DENG_FORCE_MS_4X_CONTROL (4 and 8 not taken, as before 2026-11-24), -DENG_FORCE_MS_8X_CONTROL
 * (8 not taken), -DENG_FORCE_MS_FALLBACK_CONTROL (4 and 8 kept where the backend cannot),
 * -DENG_FORCE_MS_SWITCH_CONTROL (a request applied at once,
 * mid-frame), -DENG_FORCE_MS_KEY_CONTROL (the key not gated), -DENG_FORCE_MS_CYCLE_CONTROL
 * (_CYCLE ignored). */
static int s_force_ms;          /* the samples forced in this frame: 0 off, 2, 4, 8 */
static int s_force_ms_a2c = 1;
static int s_force_ms_live;     /* the switch, the key or the cycle is on: every draw is handed its count */
static int s_force_ms_key;      /* RSX_ENGINE_FORCE_MSAA_KEY=1 */
static volatile long s_force_ms_want;   /* asked for, from the next frame on (any thread) */
static volatile long s_force_ms_why;    /* who asked last: 1 the key, 2 the cycle */
static struct { u32 every, n, next; u32 at[32]; } s_fmc;     /* RSX_ENGINE_FORCE_MSAA_CYCLE */
/* For the window caption (rsx_draw_engine_msaa_caption), since it last looked: a draw was
 * forced; the largest sample grid (sx * sy) of a target the guest declared antialiased. */
static volatile long s_ms_seen_forced, s_ms_seen_game;

static const char* eng_force_ms_name(long n) { return n == 8 ? "8x" : n == 4 ? "4x" : n == 2 ? "2x" : "off"; }

/* 2, 4 or 8 as given, else 0. */
static int eng_force_ms_valid(int n)
{
#if defined(ENG_FORCE_MS_4X_CONTROL)
    return n == 2 ? 2 : 0;
#elif defined(ENG_FORCE_MS_8X_CONTROL)
    return n == 2 || n == 4 ? n : 0;
#else
    return n == 2 || n == 4 || n == 8 ? n : 0;
#endif
}

/* The count the backend can draw for `n`: halved (8 -> 4 -> 2) while it says it cannot, down to
 * 2 (logged once per count asked for). */
static int eng_force_ms_fit(int n)
{
#ifndef ENG_FORCE_MS_FALLBACK_CONTROL
    const int asked = n;
    while (n > 2 && g.be && g.be->forced_samples_ok && !g.be->forced_samples_ok(g.be->user, (u32)n)) n /= 2;
    if (n != asked) {
        static int said[2];
        if (!said[asked == 8]) fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA: %d samples asked for, the"
                                             " backend cannot draw them: %d\n", asked, n);
        said[asked == 8] = 1;
    }
#endif
    return n;
}

static void eng_force_ms_read(void)
{
    const char* e = getenv("RSX_ENGINE_FORCE_MSAA");   /* 2, 4 or 8: single-sampled scene targets drawn multisampled (host-side) */
    const int n = e && *e ? atoi(e) : 0;
    s_force_ms = eng_force_ms_valid(n);
    if (n && !s_force_ms)
        fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA=%s: 2, 4 or 8 samples are supported; off\n", e);
    e = getenv("RSX_ENGINE_FORCE_MSAA_A2C");   /* 0: a forced draw keeps the guest's enable bit (alpha to coverage) */
    s_force_ms_a2c = !(e && *e == '0');
    e = getenv("RSX_ENGINE_FORCE_MSAA_KEY");   /* 1: the window's key (Vulkan: F9) cycles the forced samples off/2/4/8 */
    s_force_ms_key = e && *e == '1';
    memset(&s_fmc, 0, sizeof s_fmc);
    e = getenv("RSX_ENGINE_FORCE_MSAA_CYCLE");   /* diagnostic: that cycle every n frames, or at frames a,b,... */
    if (e && *e) {
        if (!strchr(e, ',')) s_fmc.every = (u32)strtoul(e, NULL, 0);
        else for (const char* p = e; *p && s_fmc.n < 32u; ) {
            char* end;
            const u32 f = (u32)strtoul(p, &end, 0);
            if (end == p) break;
            s_fmc.at[s_fmc.n++] = f;
            p = *end == ',' ? end + 1 : end;
        }
        fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA_CYCLE=%s: the forced samples cycle off -> 2x -> 4x"
                        " -> 8x -> off %s\n", e, s_fmc.every ? "every so many frames" : "at those frames");
    }
    s_force_ms_live = s_force_ms || s_force_ms_key || s_fmc.every || s_fmc.n;
    s_force_ms_want = s_force_ms;
    s_force_ms_why = 0;
    s_ms_seen_forced = s_ms_seen_game = 0;
    if (s_force_ms)
        fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA=%d: single-sampled scene targets drawn with %d samples"
                        " (alpha to coverage %s)\n", s_force_ms, s_force_ms,
                s_force_ms_a2c ? "from its own bit" : "where the guest enables it");
    if (s_force_ms_key)
        fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA_KEY=1: the window's key cycles the forced samples"
                        " off -> 2x -> 4x -> 8x -> off\n");
}

/* off -> 2 -> 4 -> 8 -> off, on the requested count (a count not taken: off); returns the new
 * request. */
static long eng_force_ms_cycle(long why)
{
    long cur = __atomic_load_n(&s_force_ms_want, __ATOMIC_SEQ_CST), nxt;
    do {
        nxt = cur == 0 ? 2 : cur == 2 ? 4 : cur == 4 ? 8 : 0;
        if (!eng_force_ms_valid((int)nxt)) nxt = 0;
    } while (!__atomic_compare_exchange_n(&s_force_ms_want, &cur, nxt, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    s_force_ms_why = why;
    return nxt;
}

int rsx_draw_engine_force_msaa_key(void)
{
#ifndef ENG_FORCE_MS_KEY_CONTROL
    if (!s_force_ms_key) return -1;
#endif
    const long n = eng_force_ms_cycle(1);
    fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA_KEY: MSAA %s asked for, from the next frame\n",
            eng_force_ms_name(n));
#ifdef ENG_FORCE_MS_SWITCH_CONTROL
    s_force_ms = (int)n;                    /* control: at once, mid-frame */
#endif
    return (int)n;
}

/* The frame boundary (eng_present, after the present): a requested count takes effect for
 * the frame that starts now, and the backend is told. */
static void eng_force_ms_frame(void)
{
    if (!s_force_ms_live) return;
#ifndef ENG_FORCE_MS_CYCLE_CONTROL
    if (s_fmc.every ? g.frames % s_fmc.every == 0u
                    : (s_fmc.next < s_fmc.n && g.frames >= s_fmc.at[s_fmc.next])) {
        if (!s_fmc.every) s_fmc.next++;
        eng_force_ms_cycle(2);
    }
#endif
    const int n = eng_force_ms_fit((int)__atomic_load_n(&s_force_ms_want, __ATOMIC_SEQ_CST));
    if (n == s_force_ms) return;
    fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA: %s -> %s from frame %u (%s)\n",
            eng_force_ms_name(s_force_ms), eng_force_ms_name(n), g.frames,
            s_force_ms_why == 2 ? "RSX_ENGINE_FORCE_MSAA_CYCLE" : "the key");
    s_force_ms = n;
    if (g.be->forced_samples_switch) g.be->forced_samples_switch(g.be->user, (u32)n);
}

const char* rsx_draw_engine_msaa_caption(void)
{
    const long forced = __atomic_exchange_n(&s_ms_seen_forced, 0, __ATOMIC_SEQ_CST);
    const long game = __atomic_exchange_n(&s_ms_seen_game, 0, __ATOMIC_SEQ_CST);
    return rsx_caption_msaa((unsigned)s_force_ms, forced != 0, (unsigned)game);
}

int rsx_draw_engine_force_msaa_mode(void) { return s_force_ms; }

/* The size of the display buffers: the first registered, the canvas before that. */
static void eng_display_size(u32* w, u32* h)
{
    for (u32 i = 0; i < 8; i++)
        if (g.display_buffers[i].valid) {
            *w = g.display_buffers[i].width; *h = g.display_buffers[i].height;
            return;
        }
    *w = g.width; *h = g.height;
}

static int eng_is_display_buffer(u32 location, u32 offset)
{
    for (u32 i = 0; i < 8; i++)
        if (g.display_buffers[i].valid && g.display_buffers[i].location == location &&
            g.display_buffers[i].offset == offset)
            return 1;
    return 0;
}

/* The samples this draw is forced to (s_force_ms), or 0: drawn as declared. */
static u32 eng_force_ms(const rsx_dsp_surface* sf, const u32* targets, u32 n_targets,
                        u32 zslot, u32 alias_drop)
{
#ifdef ENG_FORCE_MS_CONTROL
    (void)sf; (void)targets; (void)n_targets; (void)zslot; (void)alias_drop;
    return 0;
#else
    if (!s_force_ms || !g.be->set_forced_samples || !eng_multisample()) return 0;
    if (sf->antialias != 0u || sf->depth_format != 2u || !sf->zeta_pitch || zslot == ENG_INVALID)
        return 0;
    u32 dw, dh;
    eng_display_size(&dw, &dh);
    const u32 cw = sf->clip_w ? sf->clip_w : g.width, ch = sf->clip_h ? sf->clip_h : g.height;
    const eng_zdepth* z = &g.zdepths[zslot];
    if (cw != dw || ch != dh || z->w != dw || z->h != dh) return 0;
    for (u32 i = 0; i < n_targets; i++) {
        const eng_surface* s = &g.surfaces[targets[i]];
        if (s->w != dw || s->h != dh || eng_is_display_buffer(s->location, s->offset)) return 0;
        if (s->location == sf->zeta_location && s->offset == sf->zeta_offset && !((alias_drop >> i) & 1u))
            return 0;
    }
    /* The first few target sets forced, for the log. */
    static struct { u32 c, z; } seen[8];
    static u32 n_seen;
    const u32 c = g.surfaces[targets[0]].offset;
    int known = 0;
    for (u32 i = 0; i < n_seen; i++) if (seen[i].c == c && seen[i].z == sf->zeta_offset) known = 1;
    if (!known && n_seen < 8) {
        seen[n_seen].c = c; seen[n_seen].z = sf->zeta_offset; n_seen++;
        fprintf(stderr, "[rsx engine] RSX_ENGINE_FORCE_MSAA: %u:0x%08X %ux%u (%u target%s%s) with zeta"
                        " %u:0x%08X pitch %u drawn with %d samples\n",
                g.surfaces[targets[0]].location, c, cw, ch, n_targets, n_targets == 1 ? "" : "s",
                (alias_drop & 1u) ? ", left out" : "", sf->zeta_location, sf->zeta_offset,
                sf->zeta_pitch, s_force_ms);
    }
    return (u32)s_force_ms;
#endif
}

/* The ANTI_ALIASING_CONTROL a forced draw goes to the backend with (above). */
static u32 eng_force_ms_control(u32 ctl)
{
    return 0xFFFF0000u | (ctl & 0x110u) | (s_force_ms_a2c ? 1u : (ctl & 1u));
}

/* Integer colour surfaces quantize fragment outputs to 8 bits before the
 * blend (RPCS3 ROP output rounding, shader precision above Low; the float
 * formats W16Z16Y16X16, W32Z32Y32X32 and X32 do not).
 * RSX_ENGINE_ROP_ROUNDING=0 turns it off. */
static int eng_rop_rounding(u32 color_format)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("RSX_ENGINE_ROP_ROUNDING");
        on = !(e && e[0] == '0');
    }
    return on && color_format != 0x0Bu && color_format != 0x0Cu && color_format != 0x0Du;
}

static int eng_fs_on(void)
{
    if (s_fs.on < 0) {
        const char* p = getenv("RSX_ENGINE_FRAME_STATS");
        s_fs.f = (p && *p) ? fopen(p, "w") : NULL;
        if (p && *p && !s_fs.f) fprintf(stderr, "[rsx engine] RSX_ENGINE_FRAME_STATS: cannot open %s\n", p);
        if (s_fs.f)
            fputs("frame,ms,draws,draw_ms,fetch_ms,pipeline_ms,textures_ms,state_ms,"
                  "backend_draw_ms,syncs,readbacks,readback_kb,uploads,upload_kb,pipelines,"
                  "passes,submits,gpu_wait_ms,"
                  "draw_submits,draw_wait_ms,texture_submits,texture_wait_ms,"
                  "target_submits,target_wait_ms,snapshot_submits,snapshot_wait_ms,"
                  "release_submits,release_wait_ms,"
                  "sync_submits,sync_wait_ms,present_submits,present_wait_ms,"
                  "other_submits,other_wait_ms,t_ms\n", s_fs.f);
        s_fs.on = s_fs.f != NULL;
    }
    return s_fs.on;
}

/* Adds the time since *t to a stage of the current draw and restarts *t. */
static void eng_fs_lap(u64* t, int stage)
{
    if (s_fs.on <= 0) return;
    const u64 now = eng_now_us();
    s_fs.stage_us[stage] += now - *t;
    *t = now;
}

static void eng_fs_readback(u64 bytes)
{
    if (s_fs.on > 0) { s_fs.readbacks++; s_fs.readback_bytes += bytes; }
}

/* Everything submitted, complete: the guest is about to read what the GPU
 * wrote. */
static void eng_sync_guest(void)
{
    if (s_fs.on > 0) s_fs.syncs++;
    g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
}

#define ENG_FNV_BASIS 1469598103934665603ull

/* The vertex program at `start`, or NULL when it has no end within the
 * program memory. */
#ifdef ENG_VP_COPY_INLINE         /* the old layout's stride (a timing control) */
static u8 s_vp_copy[ENG_VP_MEMO][RSX_DSP_VP_INSTR * 16u + 4096u];
#else
static u8 s_vp_copy[ENG_VP_MEMO][RSX_DSP_VP_INSTR * 16u];
#endif
/* RSX_ENGINE_PROG_STATS=1: how the program lookups came out, every 2^18 draws. */
static struct { int on; u32 vp_gen, vp_cmp, vp_new, fp_same, fp_patched, fp_twin, fp_new, n; } s_pgst = { -1 };
static void eng_pg_note(u32* counter)
{
    if (s_pgst.on < 0) { const char* e = getenv("RSX_ENGINE_PROG_STATS"); s_pgst.on = e && *e == '1'; }
    if (!s_pgst.on) return;
    ++*counter;
    if (!(++s_pgst.n & 0x7FFFFu)) {
        fprintf(stderr, "[rsx engine] programs: vp by generation %u, by bytes %u, new %u;"
                        " fp same bytes %u, but for constants %u, by scan %u, new %u\n", s_pgst.vp_gen,
                s_pgst.vp_cmp, s_pgst.vp_new, s_pgst.fp_same, s_pgst.fp_patched, s_pgst.fp_twin, s_pgst.fp_new);
        s_pgst.vp_gen = s_pgst.vp_cmp = s_pgst.vp_new = 0;
        s_pgst.fp_same = s_pgst.fp_patched = s_pgst.fp_twin = s_pgst.fp_new = 0;
    }
}

/* Start slot -> the vp_memo entry (+ 1) that took this start and a generation
 * last. Only one valid entry holds a given start and generation (it is set
 * after both loops below missed it), so the index finds what the scan over
 * the entries did. Control: ENG_VP_AT_NOCHECK takes the entry as it is. */
static u8 s_vp_at[RSX_DSP_VP_INSTR];

static void eng_vp_sig(const u8* uc, u32 bytes, u64 sig[3])
{
    memcpy(&sig[0], uc, 8);
    memcpy(&sig[1], uc + ((bytes / 2u) & ~7u), 8);
    memcpy(&sig[2], uc + bytes - 8u, 8);
}

static const eng_vp_memo* eng_vp_info(u32 start)
{
    if (start >= RSX_DSP_VP_INSTR) return NULL;
    const u8* uc = (const u8*)(g.rsx.vp + start * 4);
    const u32 gen = g.rsx.vp_gen;
    if (s_vp_at[start]) {
        eng_vp_memo* m = &g.vp_memo[s_vp_at[start] - 1u];
#ifdef ENG_VP_AT_NOCHECK
        if (m->valid) { eng_pg_note(&s_pgst.vp_gen); return m; }
#endif
        if (m->valid && m->start == start && m->gen == gen) { eng_pg_note(&s_pgst.vp_gen); return m; }
    }
    for (u32 i = 0; i < ENG_VP_MEMO; i++) {
        eng_vp_memo* m = &g.vp_memo[i];
        if (!m->valid || m->start != start) continue;
        u64 sig[3];
        eng_vp_sig(uc, m->instrs * 16u, sig);
        if (sig[0] == m->sig[0] && sig[1] == m->sig[1] && sig[2] == m->sig[2] &&
            !memcmp(s_vp_copy[i], uc, m->instrs * 16u)) {
            m->gen = gen;
            s_vp_at[start] = (u8)(i + 1u);
            eng_pg_note(&s_pgst.vp_cmp);
            return m;
        }
    }
    const u32 instrs = rsx_vp_program_size_instrs(uc, (RSX_DSP_VP_INSTR - start) * 16u);
    if (!instrs) return NULL;
    eng_vp_memo* m = &g.vp_memo[g.vp_memo_next++ % ENG_VP_MEMO];
    m->valid = 1;
    m->start = start;
    m->gen = gen;
    s_vp_at[start] = (u8)(m - g.vp_memo + 1);
    m->instrs = instrs;
    memcpy(s_vp_copy[m - g.vp_memo], uc, instrs * 16u);
    eng_vp_sig(uc, instrs * 16u, m->sig);
    eng_pg_note(&s_pgst.vp_new);
    m->branch_bits_used = rsx_vp_uses_branch_bits(uc, instrs * 16u);
    rsx_vp_input_analysis analysis = { 0xFFFFu, 0 };
    m->input_mask = rsx_vp_analyze_inputs(uc, instrs * 16u, &analysis) == (int)instrs &&
                    analysis.exact && analysis.input_mask ? analysis.input_mask : 0xFFFFu;
    m->hash = eng_fnv1a(uc, instrs * 16u, ENG_FNV_BASIS);
    return m;
}

/* Are these bytes a remembered program but for its inline constant payloads
 * (a title that writes its programs out again per draw, or patches their
 * constants)? Then the instruction stream is the copy's, so size, structure
 * and identity are too, and the new constants are read from where the copy's
 * are, without the scan. Controls (test_engine_program_identity.c):
 * ENG_FP_REFRESH_NO_COMPARE takes any bytes for a remembered program,
 * ENG_FP_REFRESH_STALE keeps the old values. */
static int eng_fp_refresh(eng_fp_memo* m, const u8* all)
{
    const u32 n = m->consts->count;
    if (!m->consts_ok || (n && !m->coff_ok)) return 0;
#ifndef ENG_FP_REFRESH_NO_COMPARE
    u32 a = 0;
    for (u32 k = 0; k < n; k++) {
        const u32 o = m->coff[k];
        if (memcmp(m->copy + a, all + a, o - a)) return 0;
        a = o + 16u;
    }
    if (memcmp(m->copy + a, all + a, m->size - a)) return 0;
#endif
#ifndef ENG_FP_REFRESH_STALE
    for (u32 k = 0; k < n; k++) {
        const u32 o = m->coff[k];
        if (!memcmp(m->copy + o, all + o, 16u)) continue;
        for (u32 c = 0; c < 4u; c++)
            m->consts->values[k][c] = rsx_fp_sanitize_constant_word(rsx_fp_read_word(all + o + c * 4u));
        memcpy(m->copy + o, all + o, 16u);
    }
#endif
    return 1;
}

/* Each fp_memo entry's first instruction (never a constant payload), side by
 * side: the loop below reads it before looking at the entry. A filter only;
 * the entry's own fields decide. */
static u64 s_fp_head[ENG_FP_MEMO][2];
/* Address -> the entry (+ 1) given it last. Any entry whose copy matches the
 * bytes is the same program, so a miss here (an older entry at the address,
 * a shared slot) is found by the second loop instead: same entry, same
 * answer. Control: ENG_FP_AT_NOCHECK takes the entry without its bytes. */
static u16 s_fp_at[1024];
static u32 eng_fp_at_slot(const u8* uc) { return (u32)(((uintptr_t)uc >> 4) ^ ((uintptr_t)uc >> 14)) & 1023u; }

/* The fragment program at guest location/offset, or NULL. */
static const eng_fp_memo* eng_fp_info(u32 loc, u32 off)
{
    const u8* uc = eng_guest_ptr(NULL, loc, off, 16);
    if (!uc) return NULL;
    if (s_fp_at[eng_fp_at_slot(uc)]) {
        eng_fp_memo* m = &g.fp_memo[s_fp_at[eng_fp_at_slot(uc)] - 1u];
#ifdef ENG_FP_AT_NOCHECK
        if (m->size) { eng_pg_note(&s_pgst.fp_same); return m; }
#endif
        if (m->uc == uc && m->size) {
            const u8* all = eng_guest_ptr(NULL, loc, off, m->size);
            if (all && !memcmp(m->copy, all, m->size)) { eng_pg_note(&s_pgst.fp_same); return m; }
        }
    }
    u64 head, head2;
    memcpy(&head, uc, 8);
    memcpy(&head2, uc + 8, 8);
    for (u32 i = 0; i < ENG_FP_MEMO; i++) {
#ifndef ENG_FP_REFRESH_NO_COMPARE
        if (s_fp_head[i][0] != head || s_fp_head[i][1] != head2) continue;
#endif
        eng_fp_memo* m = &g.fp_memo[i];
#ifndef ENG_FP_REFRESH_NO_COMPARE
        if (m->head != head) continue;
#endif
        if (!m->size) continue;
        const u8* all = eng_guest_ptr(NULL, loc, off, m->size);
        if (all && eng_fp_refresh(m, all)) {
            m->uc = uc;
            s_fp_at[eng_fp_at_slot(uc)] = (u16)(i + 1u);
            eng_pg_note(&s_pgst.fp_patched);
            return m;
        }
    }
    /* New bytes, read once: size, structure and constants in one pass. A
     * known structure (a title that copies its programs per draw, or patches
     * their inline constants) needs nothing else: the rest is read from the
     * instruction words alone. A malformed program keeps hash 0 and no
     * constants, which fails its draws as before. */
    static rsx_fp_constant_block scratch;
    u64 hash = 0;
    u32 size = rsx_fp_scan(uc, ENG_FP_MAX_BYTES, ENG_FNV_BASIS, &hash, &scratch);
    const int ok = size != 0;
    if (!ok) size = rsx_fp_program_size(uc, ENG_FP_MAX_BYTES);
    const u8* all = size ? eng_guest_ptr(NULL, loc, off, size) : NULL;
    if (!all) return NULL;
    eng_fp_memo* m = NULL;
    for (u32 i = 0; ok && i < ENG_FP_MEMO && !m; i++)
        if (g.fp_memo[i].size == size && g.fp_memo[i].hash == hash) m = &g.fp_memo[i];
    const int twin = m != NULL;
    eng_pg_note(twin ? &s_pgst.fp_twin : &s_pgst.fp_new);
    if (!m) m = &g.fp_memo[g.fp_memo_next++ % ENG_FP_MEMO];
    if (m->copy_cap < size) {
        u8* n = (u8*)realloc(m->copy, size);
        if (!n) { m->size = 0; return NULL; }
        m->copy = n;
        m->copy_cap = size;
    }
    if (!m->consts && !(m->consts = (rsx_fp_constant_block*)malloc(sizeof *m->consts))) {
        m->size = 0; return NULL;
    }
    m->uc = uc;
    m->size = size;
    m->head = head;
    s_fp_head[m - g.fp_memo][0] = head;
    s_fp_head[m - g.fp_memo][1] = head2;
    s_fp_at[eng_fp_at_slot(uc)] = (u16)(m - g.fp_memo + 1);
    memcpy(m->copy, all, size);
    if (!twin) {
        static const u8 every[RSX_DSP_NUM_TEXTURES] = { 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1 };
        m->sampled = rsx_fp_texture_units(all, size);
        m->gamma_units = rsx_fp_texture_gamma_units(all, size, every);
        m->expand_units = rsx_fp_texture_expand_units(all, size, every);
        m->hash = hash;
    }
    m->consts_ok = ok;
    m->consts->count = ok ? scratch.count : 0;
    m->coff_ok = 0;
    if (ok && scratch.count) {
        if (m->coff_cap < scratch.count) {
            u16* n = (u16*)realloc(m->coff, scratch.count * sizeof *n);
            if (n) { m->coff = n; m->coff_cap = scratch.count; }
        }
        m->coff_ok = m->coff_cap >= scratch.count &&
            rsx_fp_constant_offsets(all, size, m->coff, m->coff_cap) == (int)scratch.count;
    }
    if (ok) memcpy(m->consts->values, scratch.values, scratch.count * 16u);
    return m;
}

static void eng_fp_memo_free(void)
{
    for (u32 i = 0; i < ENG_FP_MEMO; i++) {
        free(g.fp_memo[i].copy);
        free(g.fp_memo[i].coff);
        free(g.fp_memo[i].consts);
    }
    memset(g.fp_memo, 0, sizeof g.fp_memo);
    memset(g.vp_memo, 0, sizeof g.vp_memo);
    memset(s_fp_head, 0, sizeof s_fp_head);
    memset(s_fp_at, 0, sizeof s_fp_at);
    memset(s_vp_at, 0, sizeof s_vp_at);
}

static u32 eng_pipeline_slot(u64 key)
{
    return (u32)((key ^ (key >> 29)) * 0x9E3779B97F4A7C15ull >> 40) & (ENG_PIPELINE_INDEX - 1u);
}

/* ---- render state -------------------------------------------------------- */

void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* rs)
{
    memset(rs, 0, sizeof(*rs));
    rs->alpha_test_enable = rsx_dsp_reg(rsx, M_ALPHA_TEST_ENABLE) & 1;
    rs->alpha_func   = rsx_dsp_reg(rsx, M_ALPHA_FUNC);
    rs->alpha_ref_raw = rsx_dsp_reg(rsx, M_ALPHA_REF);
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(rsx, &sf);
    rs->alpha_ref_format = sf.color_format;
    rs->rt_fp16 = sf.color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16;
    rs->blend_enable = rsx_dsp_reg(rsx, M_BLEND_ENABLE) & 1;
    const u32 sfac = rsx_dsp_reg(rsx, M_BLEND_SFACTOR);
    const u32 dfac = rsx_dsp_reg(rsx, M_BLEND_DFACTOR);
    const u32 eq   = rsx_dsp_reg(rsx, M_BLEND_EQUATION);
    rs->sf_rgb = sfac & 0xFFFF; rs->sf_a = sfac >> 16;
    rs->df_rgb = dfac & 0xFFFF; rs->df_a = dfac >> 16;
    rs->eq_rgb = eq & 0xFFFF;   rs->eq_a = eq >> 16;
    rs->depth_test  = rsx_dsp_reg(rsx, M_DEPTH_TEST_ENABLE) & 1;
    rs->depth_write = rsx_dsp_reg(rsx, M_DEPTH_WRITE) & 1;
    rs->depth_func  = rsx_dsp_reg(rsx, M_DEPTH_FUNC);
    rs->cull_enable = rsx_dsp_reg(rsx, 0x183C) & 1;
    rs->cull_face   = rsx_dsp_reg(rsx, 0x1830);
    rs->front_face  = rsx_dsp_reg(rsx, 0x1834);
    /* The RAW register: a game-written 0 is a real "write no colour channel"
     * (a depth-prime pass), and rsx_dispatch_init seeds the nv40 reset value
     * so never-written reads as all-on. */
    rs->color_mask  = rsx_dsp_reg(rsx, M_COLOR_MASK);
    rs->color_mask_mrt = rsx_dsp_reg(rsx, 0x0370) & 0xFFF0u;
    rs->blend_mrt      = rsx_dsp_reg(rsx, 0x036C) & 0xEu;
    rs->stencil_enable    = rsx_dsp_reg(rsx, M_STENCIL_TEST_ENABLE) & 1;
    rs->stencil_two_sided = rsx_dsp_reg(rsx, M_TWO_SIDED_STENCIL) & 1;
    rs->s_func       = rsx_dsp_reg(rsx, M_STENCIL_FUNC);
    rs->s_func_mask  = rsx_dsp_reg(rsx, M_STENCIL_FUNC_MASK) & 0xFF;
    rs->s_write_mask = rsx_dsp_reg(rsx, M_STENCIL_MASK) & 0xFF;
    rs->s_fail       = rsx_dsp_reg(rsx, M_STENCIL_OP_FAIL);
    rs->s_zfail      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZFAIL);
    rs->s_zpass      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZPASS);
    rs->bs_func      = rsx_dsp_reg(rsx, M_BACK_STENCIL_FUNC);
    rs->bs_fail      = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_FAIL);
    rs->bs_zfail     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZFAIL);
    rs->bs_zpass     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZPASS);
    rs->depth_bounds_test = rsx_dsp_reg(rsx, M_DEPTH_BOUNDS_ENABLE) & 1;
}

/* The fields that are pipeline identity, in hash order (also the pipeline
 * memo's key, eng_pm_key). */
#define ENG_RS_KEY_FIELDS(X) \
    X(alpha_test_enable) X(alpha_func) X(blend_enable) X(sf_rgb) X(df_rgb) \
    X(sf_a) X(df_a) X(eq_rgb) X(eq_a) X(depth_test) X(depth_write) \
    X(depth_func) X(cull_enable) X(cull_face) X(front_face) X(color_mask) \
    X(color_mask_mrt) X(blend_mrt) X(rt_fp16) X(stencil_enable) \
    X(stencil_two_sided) X(s_func) X(s_func_mask) X(s_write_mask) X(s_fail) \
    X(s_zfail) X(s_zpass) X(bs_func) X(bs_fail) X(bs_zfail) X(bs_zpass) \
    X(depth_bounds_test)

u64 rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash)
{
#define ENG_HASH_FIELD(name) hash = eng_fnv1a(&rs->name, sizeof(rs->name), hash);
    /* The alpha REFERENCE is deliberately absent: it lives in the fragment
     * constant block, so a title animating a fade must not compile a new
     * pipeline per frame. Enable and compare mode still select a variant.
     * Every field is listed by name so struct padding can never be identity
     * (rsx_live_draw.c:3151-3185). */
    ENG_RS_KEY_FIELDS(ENG_HASH_FIELD)
#undef ENG_HASH_FIELD
    return hash;
}

/* ---- topology expansion -------------------------------------------------- */

/* Every expansion is bounded by the restart cuts, so a strip that the guest
 * broke with the sentinel index gets no connecting triangle across the break.
 * Missing that decode is what upstream's aa7fb63 records as "the exploded
 * spiky mesh that occluded the scene". */
u32 rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                         const u32* cuts, u32 cut_count)
{
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        return source_refs - source_refs % 3u;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON: {
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 3) total += (count - 2) * 3;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUAD_STRIP: {
        /* Two vertices per quad after the first pair, so a segment of n
         * carries (n - 2) / 2 quads and an odd trailing vertex is dropped. */
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 4) total += ((count - 2u) / 2u) * 6u;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUADS:
        return (source_refs / 4u) * 6u;
    default:
        return 0;
    }
}

static u32 eng_topology_vertex(const u32* occurrence_to_unique, u32 occurrence)
{
    return occurrence_to_unique ? occurrence_to_unique[occurrence] : occurrence;
}

void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices)
{
    u32 write = 0;
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES: {
        const u32 count = source_refs - source_refs % 3u;
        for (u32 o = 0; o < count; o++)
            indices[write++] = eng_topology_vertex(occurrence_to_unique, o);
        break;
    }
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            /* Odd triangles swap their first two vertices, so the whole strip
             * keeps one winding. */
            for (u32 i = 0; i + 2 < count; i++) {
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 1u - (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 2u);
            }
        }
        break;
    /* A polygon is a convex fan around its own first vertex, which is what
     * both of this tree's other renderers make of one. */
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            for (u32 i = 1; i + 1 < count; i++) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i + 1u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 4) continue;
            /* Every quad is split along the diagonal between the two pairs,
             * so each one keeps the strip's winding without alternating the
             * way a triangle strip has to; a cut simply starts the pairing
             * again from the segment's own first vertex. This is the
             * expansion the vtable path's emit_vertices performs. */
            for (u32 q = 0; q + 3 < count; q += 2) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 3u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0; q < source_refs / 4u; q++) {
            const u32 base = q * 4u;
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 1u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 3u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
        }
        break;
    default:
        break;
    }
}

/* Does this primitive become an indexed triangle list, and is the index buffer
 * needed at all? rsx_vertex_topology_plan answers that for the reference
 * engine, whose own expansion stops at quads. Quad strips and polygons are
 * this engine's, so their two cases are decided here rather than in the
 * shared helper, which the vendored rsx_live_draw.c also calls. */
static int eng_topology_rebuild(u32 primitive, int refs_remapped, int* indexed)
{
    if (primitive == RSX_PRIMITIVE_QUAD_STRIP ||
        primitive == RSX_PRIMITIVE_POLYGON) {
        (void)refs_remapped;
        *indexed = 1;
        return 1;
    }
    return rsx_vertex_topology_plan(primitive, refs_remapped, indexed);
}

/* ---- surfaces ------------------------------------------------------------ */

static rsx_be_format eng_surface_format(u32 color_format)
{
    switch (color_format & 0x1Fu) {
    case RSX_SURFACE_FMT_F_W16Z16Y16X16: return RSX_BE_FMT_R16G16B16A16F;
    case 0x0C: return RSX_BE_FMT_R32G32B32A32F;
    case 0x0D: return RSX_BE_FMT_R32F;
    default:   return RSX_BE_FMT_R8G8B8A8;
    }
}

/* Decode the guest's own bytes behind a colour surface into host R,G,B,A rows
 * so a freshly created target starts with what the title CPU-initialised it
 * to. Returns the staging pointer, or NULL when the bytes are unreadable or
 * the format is not one the decoder handles. */
static const void* eng_surface_seed(u32 location, u32 offset, u32 w, u32 h,
                                    rsx_be_format fmt, u32* out_row_bytes)
{
    *out_row_bytes = 0;
    if (fmt != RSX_BE_FMT_R8G8B8A8) return NULL;
    /* Only a surface in IO-mapped MAIN memory is seeded. RSX local memory is
     * reserved and not backed by this tree's guest VM -- runtime/memory/vm.h
     * maps the whole space PROT_NONE and commits main memory and the stacks,
     * leaving a runner to commit what its own title needs -- so reading a VRAM
     * surface's backing would fault long before it could help. Both halves are
     * checked: the DMA context says which space the offset is in, and the IO
     * table says the page is really mapped. */
    if (location != RSX_LOCATION_MAIN ||
        (!s_guest_reader && !cellGcmResolveIO(offset))) return NULL;
    rsx_tex_layout tl;
    /* A8R8G8B8 with the LN bit: a surface is linear, never swizzled. */
    rsx_texture_layout(0x85u | 0x20u, w, h, &tl);
    if (!tl.face_bytes || !tl.dst_row_bytes) return NULL;
    const u8* src = eng_guest_ptr(NULL, location, offset, tl.face_bytes);
    if (!src) return NULL;
    const u32 bytes = tl.dst_row_bytes * tl.rows;
    if (g.tex_staging_cap < bytes) {
        u8* n = (u8*)realloc(g.tex_staging, bytes);
        if (!n) return NULL;
        g.tex_staging = n;
        g.tex_staging_cap = bytes;
    }
    rsx_texture_decode(g.tex_staging, tl.dst_row_bytes, src, w, h, &tl,
                       rsx_texture_argb_is_rgba());
    *out_row_bytes = tl.dst_row_bytes;
    return g.tex_staging;
}

/* The surface and zeta tables keep every target a title has rendered to, and
 * nothing used to take an entry out. A title that runs through enough scenes
 * fills both 64-entry tables, and a target created after that got no slot: a
 * shadow map was rendered nowhere and read back as zeros from guest memory, so
 * every shadow it casts was lost. A full table now gives up the entry used
 * longest ago, if that was before the previous frame; anything this frame or
 * the last one used stays, and with nothing older the table is too small for
 * the frame and the caller gets no slot, as before. What an evicted target
 * held and guest memory never got is gone, as it is for any address the
 * engine never saw. Returns the slot, or ENG_INVALID. */
#define ENG_EVICT_MIN_AGE 2u
static u32 eng_oldest_slot(const char* what, const u32* last_use, size_t stride, u32 n, u32 keep)
{
    u32 best = ENG_INVALID, best_use = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 use = *(const u32*)((const u8*)last_use + i * stride);
        if (i == keep || g.frames - use < ENG_EVICT_MIN_AGE) continue;
        if (best == ENG_INVALID || use < best_use) { best = i; best_use = use; }
    }
    static u32 evict_logs = 0, full_logs = 0;
    if (best != ENG_INVALID ? PS3_LOG_FIRST(evict_logs, 4) : PS3_LOG_FIRST(full_logs, 8))
        fprintf(stderr, "[rsx engine] %s table full: %s\n", what,
                best == ENG_INVALID ? "every entry was used this frame or the last, none evicted"
                                    : "evicting the least recently used");
    return best;
}

/* The colour target for this (location, offset), created or reallocated when
 * the size or format moved. Returns a slot index, or ENG_INVALID.
 * rsx_live_draw.c's surface_get (2605-2690).
 *
 * A smaller clip on the same rows is the same memory, not a new surface: with
 * the same format and pitch, RSX draws into the top-left of what is already
 * there. God of War: Ascension renders its scene into a 1280x720 target, then
 * runs a 640x360 pass at the same address and pitch and copies the full
 * 1280x720 out for its SPU anti-aliasing; recreating the target at 640x360
 * lost the scene and left that quarter of the frame black.
 *
 * Only on the same sample grid, though: an antialiased target is stored at
 * sample resolution, so the same memory declared without antialiasing is a
 * different layout, and drawing it into the larger target would squeeze the
 * frame into its left part. */
static u32 eng_surface_get(u32 location, u32 offset, u32 want_w, u32 want_h,
                          rsx_be_format want_fmt, u32 pitch, u32 aa_grid)
{
    if (!want_w) want_w = g.width;
    if (!want_h) want_h = g.height;

    u32 slot = ENG_MAX_SURFACES;
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].location == location && g.surfaces[i].offset == offset) {
            const eng_surface* s = &g.surfaces[i];
            if (s->fmt == want_fmt &&
                ((s->w == want_w && s->h == want_h) ||
                 (pitch && s->pitch == pitch && s->aa_grid == aa_grid &&
                  s->w >= want_w && s->h >= want_h))) {
                g.surfaces[i].last_use = g.frames;
                eng_wc_reload(i);
                return i;
            }
            slot = i;
            break;
        }

    /* Never destroy a usable render target because one malformed command
     * decoded a guest pointer as clip dimensions. */
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM) {
        static u32 logs = 0;
        if (PS3_LOG_FIRST(logs, 8))
            fprintf(stderr, "[rsx engine] rejected implausible surface 0x%X %ux%u;"
                            " keeping the %s target\n", offset, want_w, want_h,
                    slot < ENG_MAX_SURFACES ? "existing" : "absent");
        return slot < ENG_MAX_SURFACES ? slot : ENG_INVALID;
    }
    int evicted = 0;
    if (slot == ENG_MAX_SURFACES) {
        if (g.n_surfaces < ENG_MAX_SURFACES) {
            slot = g.n_surfaces;
        } else {
            slot = eng_oldest_slot("surface", &g.surfaces[0].last_use, sizeof(eng_surface),
                                   g.n_surfaces, g.last_present_surface);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    u32 seed_row = 0;
    const void* seed = eng_surface_seed(location, offset, want_w, want_h,
                                        want_fmt, &seed_row);
    const u32 handle = g.be->color_target_create(g.be->user, want_fmt,
                                                 want_w, want_h, seed, seed_row);
    if (!handle)
        return (!evicted && slot < g.n_surfaces && g.surfaces[slot].handle) ? slot : ENG_INVALID;

    eng_surface* s = &g.surfaces[slot];
    if (s->feedback) { g.be->texture_release(g.be->user, s->feedback); s->feedback = 0; }
    if (s->mip_chain) { g.be->texture_release(g.be->user, s->mip_chain); s->mip_chain = 0; }
    if (s->handle) g.be->color_target_release(g.be->user, s->handle);
    eng_wc_unlock(slot);
    s_wc[slot].newer = 0;
    g.surf_gen++;
    s->location = location; s->offset = offset;
    s->w = want_w; s->h = want_h; s->fmt = want_fmt; s->aa_grid = aa_grid;
    s->handle = handle;
    s->color_serial = 0;
    s->guest_dirty = 0;
    s->last_use = g.frames;
    if (slot == g.n_surfaces) g.n_surfaces++;
    eng_addr_log("target", location, offset, want_w, want_h, (u32)want_fmt);
    { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 16))
        fprintf(stderr, "[rsx engine] surface %u:0x%08X %ux%u fmt %d%s\n",
                location, offset, want_w, want_h, (int)want_fmt,
                seed ? " (seeded from guest memory)" : ""); }
    return slot;
}

/* The colour targets SET_SURFACE_COLOR_TARGET names, as slots into
 * g.surfaces, with A first. One for an ordinary draw; an MRT set adds B, C
 * and D, each created at target A's size and format, which is the rule the
 * vtable path's target_for binds by. Resolution stops at the first member
 * that cannot be created, as that path stops at the first gap. Returns how
 * many were resolved, or 0. */
static u32 eng_current_target_set(u32 slots[RSX_BE_MAX_COLOR_TARGETS])
{
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    /* SET_SURFACE_COLOR_TARGET 2 selects B alone; every other value starts at
     * A, and the MRT selectors add B, C and D on top of it. */
    const u32 sel = (sf.color_target == CELL_GCM_SURFACE_TARGET_1) ? 1u : 0u;
    const rsx_be_format fmt = eng_surface_format(sf.color_format);
    const u32 aa_grid = sf.aa_sx | (sf.aa_sy << 8);
    const u32 first = eng_surface_get(sf.color_location[sel], sf.color_offset[sel],
                                      sf.clip_w, sf.clip_h, fmt, sf.color_pitch[sel], aa_grid);
    if (first == ENG_INVALID) return 0;
    g.surfaces[first].pitch = sf.color_pitch[sel];
    slots[0] = first;
    u32 n = 1;

    static const u32 mrt_from[3] = {
        CELL_GCM_SURFACE_TARGET_MRT1, CELL_GCM_SURFACE_TARGET_MRT2,
        CELL_GCM_SURFACE_TARGET_MRT3
    };
    for (u32 i = 0; i < 3; i++) {
        if (sf.color_target < mrt_from[i]) break;
        /* At A's size, which may be larger than the clip (see above): the
         * framebuffer takes A's extent, and every attachment must cover it. */
        const u32 slot = eng_surface_get(sf.color_location[i + 1],
                                         sf.color_offset[i + 1],
                                         g.surfaces[first].w, g.surfaces[first].h, fmt,
                                         sf.color_pitch[i + 1], aa_grid);
        if (slot == ENG_INVALID) break;
        g.surfaces[slot].pitch = sf.color_pitch[i + 1];
        /* A set naming one buffer twice would attach the same target twice,
         * which no host API allows. */
        int seen = 0;
        for (u32 k = 0; k < n; k++) if (slots[k] == slot) seen = 1;
        if (seen) break;
        slots[n++] = slot;
    }
    return n;
}

/* ---- coherence with guest memory around 2D transfers ------------------- */

/* Bytes per pixel of a surface a 2D transfer can touch: A8R8G8B8, and the
 * FP16 RGBA target an HDR pass renders into (Twisted Metal copies its bloom
 * out of one for the SPU post-FX). 0 for any other format. */
static u32 eng_transfer_bpp(rsx_be_format fmt)
{
    switch (fmt) {
    case RSX_BE_FMT_R8G8B8A8:      return 4u;
    case RSX_BE_FMT_R16G16B16A16F: return 8u;
    default:                       return 0u;
    }
}

/* The surface holding guest bytes [offset, offset + pitch * h), with the byte
 * position of `offset` inside its row (*xb) and its row (*y). Only a surface
 * laid out with the transfer's own pitch qualifies: another pitch puts the
 * rows elsewhere. The CLOSEST base at or below the address wins: surfaces'
 * guest ranges overlap, and an FP16 target right after an RGBA8 one must not
 * resolve into the RGBA8 one's rows (rsx_live_draw.c's resolve takes the same
 * rule, and its comment records copying out of a stale surface at 0x0 before
 * it did). */
static u32 eng_surface_at(u32 location, u32 offset, u32 pitch, u32* xb, u32* y)
{
    u32 best = ENG_INVALID;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const eng_surface* s = &g.surfaces[i];
        if (!s->handle || s->location != location || offset < s->offset) continue;
        const u32 bpp = eng_transfer_bpp(s->fmt);
        if (!bpp || s->pitch != pitch) continue;
        const u32 d = offset - s->offset;
        if (d / pitch >= s->h || d % pitch >= s->w * bpp) continue;
        if (best != ENG_INVALID && g.surfaces[best].offset > s->offset) continue;
        best = i;
        *xb = d % pitch;
        *y = d / pitch;
    }
    return best;
}

static u8* s_coherence_rows;
static u32 s_coherence_cap;

/* RSX_ENGINE_COHERENCE_LOG=<n>: log the first n transfers the engine syncs,
 * with how many non-zero pixels moved -- the question when a composite comes
 * out black is whether the GPU surface had anything in it. */
/* RSX_ENGINE_RB_STATS=1: every 120 frames, the guest-memory stores of GPU
 * results by cause (count, ms), and how long the FIFO thread waited for the
 * engine lock while another thread held it. */
enum { RB_WC_FIFO, RB_WC_OTHER, RB_FENCE, RB_REINTERP, RB_MIPCHAIN, RB_ZGUEST, RB_EXTERNAL, RB_N };
static const char* const s_rb_name[RB_N] = { "wc-fifo", "wc-other", "fence", "reinterp",
                                             "mipchain", "zguest", "external" };
static struct { int on; unsigned long fifo_tid; u32 n[RB_N]; u64 us[RB_N]; u64 lock_wait_us; u32 lock_waits; } s_rb = { -1 };
static int eng_rb_on(void)
{
    if (s_rb.on < 0) { const char* e = getenv("RSX_ENGINE_RB_STATS"); s_rb.on = e && *e == '1'; }
    return s_rb.on;
}
static void eng_rb_add(int cause, u64 t0) { s_rb.n[cause]++; s_rb.us[cause] += eng_now_us() - t0; }
static void eng_rb_emit(u32 frame)
{
    if (frame % 120u) return;
    char buf[512]; int k = snprintf(buf, sizeof buf, "[rb-stats] frame %u lockwait %u/%.1fms", frame,
                                    s_rb.lock_waits, s_rb.lock_wait_us / 1000.0);
    for (int i = 0; i < RB_N; i++)
        if (s_rb.n[i] && k < (int)sizeof buf)
            k += snprintf(buf + k, sizeof buf - (size_t)k, " %s %u/%.1fms", s_rb_name[i], s_rb.n[i], s_rb.us[i] / 1000.0);
    fprintf(stderr, "%s\n", buf);
    memset(s_rb.n, 0, sizeof s_rb.n); memset(s_rb.us, 0, sizeof s_rb.us);
    s_rb.lock_wait_us = 0; s_rb.lock_waits = 0;
}

/* RSX_ENGINE_FETCH_STATS=1: every 120 frames, where dc_fetch's time went
 * (reference build, remap, decode, vcache) and what it fetched. */
enum { FT_VCACHE, FT_REFS, FT_SF, FT_REMAP, FT_PREP, FT_DECODE, FT_STORE, FT_SCAN, FT_BUILD, FT_OCC,
       FT_RESERVE, FT_N };
static const char* const s_ft_name[FT_N] = { "vcache", "refs", "sfetch", "remap", "prep", "decode", "store",
                                             "sf:scan", "sf:build", "sf:occ", "reserve" };
/* sf_bytes: shader-fetch bytes built. Of those, sf_dup had the same layout and
 * range earlier in the frame, sf_static the same and the same content in an
 * earlier frame (what a per-frame or a persistent cache could save). */
static struct { int on; u64 us[FT_N]; u64 draws, idx_draws, arr_draws, imm_draws, inl_draws, hits;
                u64 refs, uniq, attr_verts, span, sf_bytes, sf_dup, sf_static; } s_ft = { -1 };
/* RSX_ENGINE_FETCH_STATS_STREAMS=1 (with RSX_ENGINE_FETCH_STATS=1): the source
 * bytes of the same builds per stream (attributes sharing a buffer are one),
 * in 256-byte blocks by address (rsx_fetch_stream_stats.h). A draw is allfixed
 * when every whole block it read was fixed or dup, none when no block was. */
#include "rsx_fetch_stream_stats.h"
static struct { u64 draws, one, all_fixed, mixed, none, small, spans, spans_fixed, span_fixed_bytes,
                all_fixed_bytes, mixed_same, mixed_blk; rsx_fss_counts tot, loc[2]; } s_fts;
static int eng_fts_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_ENGINE_FETCH_STATS_STREAMS"); on = e && *e == '1'; }
    return on;
}
static void eng_fts_emit(u32 frame)
{
    fprintf(stderr, "[fetch-streams] frame %u /120f: draws %llu onespan %llu allfixed %llu mixed %llu none %llu small %llu"
        " | srcKB %llu blkKB %llu fixedKB %llu dupKB %llu changedKB %llu freshKB %llu"
        " | local blkKB %llu fixedKB %llu dupKB %llu | main blkKB %llu fixedKB %llu dupKB %llu"
        " | spans %llu fixed %llu fixedspanKB %llu allfixedKB %llu mixedsameKB %llu mixedblkKB %llu\n",
        frame, s_fts.draws, s_fts.one, s_fts.all_fixed, s_fts.mixed, s_fts.none, s_fts.small,
        s_fts.tot.bytes >> 10, s_fts.tot.blk >> 10, s_fts.tot.fixed >> 10, s_fts.tot.dup >> 10,
        s_fts.tot.changed >> 10, s_fts.tot.fresh >> 10,
        s_fts.loc[0].blk >> 10, s_fts.loc[0].fixed >> 10, s_fts.loc[0].dup >> 10,
        s_fts.loc[1].blk >> 10, s_fts.loc[1].fixed >> 10, s_fts.loc[1].dup >> 10,
        s_fts.spans, s_fts.spans_fixed, s_fts.span_fixed_bytes >> 10, s_fts.all_fixed_bytes >> 10,
        s_fts.mixed_same >> 10, s_fts.mixed_blk >> 10);
    memset(&s_fts, 0, sizeof s_fts);
}
static int eng_ft_on(void)
{
    if (s_ft.on < 0) { const char* e = getenv("RSX_ENGINE_FETCH_STATS"); s_ft.on = e && *e == '1'; }
    return s_ft.on;
}
/* TEMP diagnostic (RSX_ENGINE_FETCH_SLOW): the process's page faults by fetch
 * stage, each lap taking those since the previous one (process-wide: other
 * threads' faults land in whichever lap runs). */
static int s_ft_pf_on;
static u64 s_ft_pf[FT_N], s_ft_pf_last;
static u64 eng_pagefaults(void)
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    pmc.cb = sizeof pmc;
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc) ? pmc.PageFaultCount : 0;
#else
    return 0;
#endif
}
static void eng_ft_lap(int k, u64* t)
{
    if (s_ft.on > 0) { const u64 n = eng_now_us(); s_ft.us[k] += n - *t; *t = n; }
    if (s_ft_pf_on) { const u64 pf = eng_pagefaults(); s_ft_pf[k] += pf - s_ft_pf_last; s_ft_pf_last = pf; }
}
static void eng_ft_emit(u32 frame)
{
    if (frame % 120u) return;
    char buf[900]; int k = snprintf(buf, sizeof buf,
        "[fetch-stats] frame %u /120f: draws %llu idx %llu arr %llu imm %llu inl %llu hit %llu refs %llu uniq %llu span %llu attrv %llu sfKB %llu dupKB %llu staticKB %llu |",
        frame, s_ft.draws, s_ft.idx_draws, s_ft.arr_draws, s_ft.imm_draws, s_ft.inl_draws, s_ft.hits,
        s_ft.refs, s_ft.uniq, s_ft.span, s_ft.attr_verts, s_ft.sf_bytes >> 10, s_ft.sf_dup >> 10, s_ft.sf_static >> 10);
    for (int i = 0; i < FT_N; i++)
        k += snprintf(buf + k, sizeof buf - (size_t)k, " %s %.1fms", s_ft_name[i], s_ft.us[i] / 1000.0);
    fprintf(stderr, "%s\n", buf);
    if (eng_fts_on()) eng_fts_emit(frame);
    memset(&s_ft.us, 0, sizeof s_ft - offsetof(__typeof__(s_ft), us));
}

static int eng_coherence_log(void)
{
    static int left = -1;
    if (left < 0) { const char* e = getenv("RSX_ENGINE_COHERENCE_LOG"); left = e ? atoi(e) : 0; }
    return left > 0 ? left-- : 0;
}

/* Pixels of `bpp` bytes whose colour (the first three quarters: R,G,B) is
 * not all zero. */
static u32 eng_nonzero_pixels(const u8* rows, u32 n, u32 bpp)
{
    u32 k = 0;
    for (u32 i = 0; i < n; i++, rows += bpp) {
        u8 any = 0;
        for (u32 b = 0; b < bpp * 3u / 4u; b++) any |= rows[b];
        k += any != 0;
    }
    return k;
}

static u8* eng_coherence_buffer(u32 bytes)
{
    if (s_coherence_cap < bytes) {
        u8* n = (u8*)realloc(s_coherence_rows, bytes);
        if (!n) return NULL;
        s_coherence_rows = n;
        s_coherence_cap = bytes;
    }
    return s_coherence_rows;
}

/* One row of 32-bit pixels between the backend's R,G,B,A and the guest's
 * A8R8G8B8 bytes (or straight through with TEX_RGBA). Copied a byte at a
 * time, with the TEX_RGBA test inside the loop, these two conversions were
 * about a quarter of the FIFO thread's time while Twisted Metal booted; at
 * the -O2 the runtime builds with, GCC vectorises neither form. Each pixel is
 * one 32-bit rotate instead: bytes s0..s3 load as s0 | s1<<8 | s2<<16 | s3<<24
 * on a little-endian host (ps3emu/endian.h), so rotating left by 8 gives
 * s3,s0,s1,s2 (to the guest) and right by 8 gives s1,s2,s3,s0 (from it). */
static void eng_row_convert(u8* dst, const u8* src, u32 w, int rgba, int to_guest)
{
    if (rgba) { memcpy(dst, src, (size_t)w * 4u); return; }
    for (u32 c = 0; c < w; c++) {
        u32 v;
        memcpy(&v, src + (size_t)c * 4u, 4);
        v = to_guest ? (v << 8) | (v >> 24) : (v >> 8) | (v << 24);
        memcpy(dst + (size_t)c * 4u, &v, 4);
    }
}

/* What a guest read of [offset, +w 32-bit pixels) x h rows of a surface
 * reads back: n surface pixels from (x, y), of which `bytes` from byte
 * `skip` of each row go to guest memory. 0 when no surface holds it. */
typedef struct { u32 location, offset, pitch, slot, x, y, n, h, bytes, skip, bpp; } eng_read_plan;

static int eng_guest_read_plan(u32 location, u32 offset, u32 pitch, u32 w, u32 h, eng_read_plan* p)
{
    if (!g.ready || !pitch || !w || !h) return 0;
    u32 xb = 0, y = 0;
    const u32 slot = eng_surface_at(location, offset, pitch, &xb, &y);
    if (slot == ENG_INVALID) {
        if (eng_coherence_log())
            fprintf(stderr, "[rsx engine] guest_read %u:0x%08X %ux%u: no surface\n",
                    location, offset, w, h);
        return 0;
    }
    if (s_wc[slot].newer) return 0;     /* guest memory is newer than the surface */
    const eng_surface* s = &g.surfaces[slot];
    const u32 bpp = eng_transfer_bpp(s->fmt);
    /* The transfer counts 32-bit pixels, so w * 4 bytes per row; an FP16
     * surface pixel is two of them. Read back every surface pixel those bytes
     * touch, then store exactly the bytes. */
    u32 bytes = w * 4u;
    if (xb + bytes > s->w * bpp) bytes = s->w * bpp - xb;
    if (y + h > s->h) h = s->h - y;
    p->location = location; p->offset = offset; p->pitch = pitch;
    p->slot = slot; p->bpp = bpp; p->y = y; p->h = h; p->bytes = bytes;
    p->x = xb / bpp; p->skip = xb % bpp;
    p->n = (p->skip + bytes + bpp - 1u) / bpp;
    return 1;
}

static void eng_guest_read_store(const eng_read_plan* p, u8* rows);

static void eng_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h, int sync)
{
    eng_read_plan p;
    if (!g.be->readback || !eng_guest_read_plan(location, offset, pitch, w, h, &p)) return;
    u8* rows = eng_coherence_buffer(p.n * p.bpp * p.h);
    if (!rows) return;
    if (sync) eng_sync_guest();
    g.be->readback(g.be->user, g.surfaces[p.slot].handle, p.x, p.y, p.n, p.h, rows, p.n * p.bpp);
    eng_guest_read_store(&p, rows);
}

/* Rows read back by a plan, into guest memory as RSX lays them out. */
static void eng_guest_read_store(const eng_read_plan* p, u8* rows)
{
    const eng_surface* s = &g.surfaces[p->slot];
    const u32 location = p->location, offset = p->offset, pitch = p->pitch;
    const u32 n = p->n, h = p->h, bpp = p->bpp, bytes = p->bytes, skip = p->skip;
    eng_fs_readback((u64)n * bpp * h);
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] guest_read %u:0x%08X %ux%u <- surface 0x%08X (%u bpp) at %u,%u:"
                        " %u non-zero pixels\n", location, offset, bytes / 4u, h, s->offset, bpp, p->x, p->y,
                eng_nonzero_pixels(rows, n * h, bpp));
    const int rgba = rsx_texture_argb_is_rgba();
    for (u32 r = 0; r < h; r++) {
        u8* dst = (u8*)eng_guest_ptr(NULL, location, offset + r * pitch, bytes);
        if (!dst) return;
        u8* src = rows + (size_t)r * n * bpp;
        if (bpp == 8u) {
            /* R,G,B,A halves, each stored big-endian: the layout
             * rsx_texture_decode reads W16_Z16_Y16_X16_FLOAT from. */
            for (u32 c = 0; c < n * 4u; c++) {
                const u8 t = src[2 * c]; src[2 * c] = src[2 * c + 1]; src[2 * c + 1] = t;
            }
        } else if (!rgba) {
            eng_row_convert(src, src, n, 0, 1);   /* in place: one pixel per load/store */
        }
        memcpy(dst, src + skip, bytes);
    }
}

void rsx_draw_engine_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    const u64 t0 = eng_rb_on() ? eng_now_us() : 0;
    ENG_LOCK();
    eng_guest_read(location, offset, pitch, w, h, 1);
    ENG_UNLOCK();
    if (t0) eng_rb_add(RB_EXTERNAL, t0);
}

static void eng_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h);

void rsx_draw_engine_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    ENG_LOCK();
    eng_guest_wrote(location, offset, pitch, w, h);
    ENG_UNLOCK();
}

static void eng_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    if (!g.ready || !g.be->color_target_write || !pitch || !w || !h) return;
    u32 x = 0, y = 0;
    const u32 slot = eng_surface_at(location, offset, pitch, &x, &y);
    /* color_target_write takes R,G,B,A bytes: an A8R8G8B8 surface only. */
    if (slot == ENG_INVALID || g.surfaces[slot].fmt != RSX_BE_FMT_R8G8B8A8) {
        if (eng_coherence_log())
            fprintf(stderr, "[rsx engine] guest_wrote %u:0x%08X %ux%u: no A8R8G8B8 surface\n",
                    location, offset, w, h);
        return;
    }
    x /= 4u;
    const eng_surface* s = &g.surfaces[slot];
    if (x + w > s->w) w = s->w - x;
    if (y + h > s->h) h = s->h - y;
    u8* rows = eng_coherence_buffer(w * 4u * h);
    if (!rows) return;
    const int rgba = rsx_texture_argb_is_rgba();
    for (u32 r = 0; r < h; r++) {
        const u8* src = eng_guest_ptr(NULL, location, offset + r * pitch, w * 4u);
        if (!src) return;
        eng_row_convert(rows + (size_t)r * w * 4u, src, w, rgba, 0);
    }
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] guest_wrote %u:0x%08X %ux%u -> surface 0x%08X at %u,%u:"
                        " %u non-zero pixels\n", location, offset, w, h, s->offset, x, y,
                eng_nonzero_pixels(rows, w * h, 4u));
    g.be->color_target_write(g.be->user, s->handle, x, y, w, h, rows, w * 4u);
}

static u32 eng_current_surface(void)
{
    u32 slots[RSX_BE_MAX_COLOR_TARGETS];
    return eng_current_target_set(slots) ? slots[0] : ENG_INVALID;
}

/* ---- per-zeta depth ------------------------------------------------------ */

/* One depth target per guest zeta address. Sharing a single resource across a
 * title's shadow, scene and post passes cross-contaminates later depth tests;
 * upstream's ef3271b records that as "the black player-character mass". */
static void eng_zdepth_extend(eng_zdepth* z, u32 rt_w, u32 rt_h)
{
    if (!rt_w) rt_w = g.width;
    if (!rt_h) rt_h = g.height;
    if (rt_w > z->ext_w) z->ext_w = rt_w < z->w ? rt_w : z->w;
    if (rt_h > z->ext_h) z->ext_h = rt_h < z->h ? rt_h : z->h;
}

static u32 eng_zdepth_get(u32 location, u32 offset, u32 rt_w, u32 rt_h)
{
    /* The attachment must cover the whole canvas: an early pass declaring a
     * smaller clip than the live viewport otherwise gets a target the host
     * API rejects when a later, larger pass binds it. */
    u32 want_w = rt_w > g.width ? rt_w : g.width;
    u32 want_h = rt_h > g.height ? rt_h : g.height;
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM)
        return ENG_INVALID;

    u32 slot = ENG_MAX_ZDEPTHS;
    for (u32 i = 0; i < g.n_zdepths; i++) {
        eng_zdepth* z = &g.zdepths[i];
        if (z->location == location && z->offset == offset) {
            if (z->w >= want_w && z->h >= want_h) {
                z->last_use = g.frames;
                eng_zdepth_extend(z, rt_w, rt_h);
                return i;
            }
            slot = i;
            if (want_w < z->w) want_w = z->w;
            if (want_h < z->h) want_h = z->h;
            break;
        }
    }
    int evicted = 0;
    if (slot == ENG_MAX_ZDEPTHS) {
        if (g.n_zdepths < ENG_MAX_ZDEPTHS) {
            slot = g.n_zdepths;
        } else {
            slot = eng_oldest_slot("zeta", &g.zdepths[0].last_use, sizeof(eng_zdepth),
                                   g.n_zdepths, ENG_INVALID);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    const u32 handle = g.be->depth_target_create(g.be->user, want_w, want_h);
    if (!handle)
        return (!evicted && slot < g.n_zdepths && g.zdepths[slot].handle) ? slot : ENG_INVALID;

    eng_zdepth* z = &g.zdepths[slot];
    /* The old size's snapshot goes with it: it can never be valid again. */
    if (z->snapshot && g.be->texture_release) g.be->texture_release(g.be->user, z->snapshot);
    if (z->handle) g.be->depth_target_release(g.be->user, z->handle);
    if (z->conv) g.be->texture_release(g.be->user, z->conv);
    if (z->snapshot) g.be->texture_release(g.be->user, z->snapshot);
    z->conv = 0;
    g.surf_gen++;
    z->location = location; z->offset = offset;
    z->w = want_w; z->h = want_h;
    z->handle = handle;
    z->snapshot = 0;
    z->cleared = 0;
    z->had_write = 0;
    z->snapshot_valid = 0;
    z->depth_serial = 0;
    z->guest_dirty = 0;
    z->last_use = g.frames;
    z->ext_w = z->ext_h = 0;
    eng_zdepth_extend(z, rt_w, rt_h);

    if (slot == g.n_zdepths) g.n_zdepths++;
    return slot;
}

/* A depth target read back as a texture, but only once the pass has executed
 * a depth-WRITING draw: a write-enable bit alone does not prove the pass
 * produced a usable depth map, and a clear-only zeta falls through to guest
 * memory instead (rsx_live_draw.c:6016-6018, 6265-6269). */
static u32 eng_zdepth_snapshot(u32 slot, u32 tex_w, u32 tex_h)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->handle || !z->had_write) return 0;
    /* The texture covers the top-left tex_w x tex_h of the zeta. The host
     * depth target is at least canvas-sized (eng_zdepth_get), so a 128x160
     * shadow map lives in the corner of a 1280x720 image; resolving all of it
     * stretched the texture's normalized coordinates over the whole canvas
     * and the lookups landed outside the map. The snapshot is the region the
     * texture names, copied 1:1 from the top-left (as the Vulkan backend's
     * copy already does). */
    const u32 w = (tex_w && tex_w < z->w) ? tex_w : z->w;
    const u32 h = (tex_h && tex_h < z->h) ? tex_h : z->h;
    if (z->snapshot_valid && z->snapshot && z->snap_w == w && z->snap_h == h)
        return z->snapshot;
    if (!g.be->depth_snapshot) return 0;
    const u32 tex = g.be->depth_snapshot(g.be->user, z->handle, w, h);
    if (!tex) return 0;
    /* The stale copy goes. A depth clear invalidates the snapshot and the
     * next read takes a new one, so a shadow map cleared and read every frame
     * used to leak one backend texture a frame per depth target, until the
     * backend's object table filled and new textures came back as 0. The
     * Metal backend keeps a released object until no recorded draw can still
     * name it; the Vulkan one hands back the same handle, refilled. */
    if (z->snapshot && z->snapshot != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->snapshot);
    z->snapshot = tex;
    z->snap_w = w;
    z->snap_h = h;
    z->snapshot_valid = 1;
    return tex;
}

/* PS3RECOMP_ENG_DEPTH_VIA_GUEST=1 (read at engine init): a depth target read
 * as A8R8G8B8 or DEPTH16 goes through guest memory even when the backend can
 * convert it itself (eng_zdepth_as_color). */
static int s_depth_via_guest;

/* A Z24S8 depth target read as a linear A8R8G8B8 texture of its own pitch:
 * a deferred renderer rebuilding depth from the bytes. Storing it into guest
 * memory for that (eng_zdepth_to_guest) waits for the GPU, converts on the CPU
 * and decodes and uploads the texture again, every time the depth changed:
 * at several reads a frame that is most of the FIFO thread. The backend
 * converts it on the GPU instead, in command order, into the texels the
 * decode would give, and the unit samples a view of that with its own
 * crossbar. Guest memory is left as it was (guest_dirty stays set for any
 * other reader). That holds for the zeta still bound too: a title may read
 * its depth with depth writes off and the zeta left in place, and the
 * conversion, in command order, takes the depth as the draws so far left it,
 * which is what the store reads back.
 * A Z16 depth target read as a linear DEPTH16 texture of its own pitch, a
 * shadow map, takes the same way: without it every read of a freshly
 * rendered shadow map is a wait for the GPU plus a decode and an upload of
 * up to 2 MB. Returns the view, or 0 for the store through guest memory. */
static u32 eng_zdepth_as_color(u32 slot, const rsx_dsp_texture* t)
{
    eng_zdepth* z = &g.zdepths[slot];
    const u32 base_fmt = t->format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
    const int z16 = z->zfmt == 1u;      /* SURFACE_FORMAT Z16 */
    const int bytes = base_fmt == RSX_TEX_FMT_A8R8G8B8 && !z16 && !rsx_texture_argb_is_rgba();
    const int d16 = base_fmt == RSX_TEX_FMT_DEPTH16 && z16;
    if (s_depth_via_guest || !g.be->depth_as_color || !g.be->surface_view ||
        !z->handle || !(bytes || d16) || !(t->format & RSX_TEX_FMT_LINEAR) ||
        t->cubemap || t->dimension == 3 || t->mipmaps > 1)
        return 0;
    const u32 used_w = z->used_w < z->w ? z->used_w : z->w;
    const u32 used_h = z->used_h < z->h ? z->used_h : z->h;
    if (!t->width || !t->height || t->width > used_w || t->height > used_h ||
        t->pitch != z->pitch)
        return 0;
    if (!z->conv || z->conv_serial != z->depth_serial || z->conv_fmt != base_fmt ||
        z->conv_w != t->width || z->conv_h != t->height) {
        const u32 tex = g.be->depth_as_color(g.be->user, z->handle, t->width, t->height,
                                             base_fmt);
        if (!tex) return 0;
        /* A backend may refill and return the image it gave last time. */
        if (z->conv && z->conv != tex) g.be->texture_release(g.be->user, z->conv);
        z->conv = tex;
        z->conv_w = t->width; z->conv_h = t->height; z->conv_fmt = base_fmt;
        z->conv_serial = z->depth_serial;
    }
    return g.be->surface_view(g.be->user, z->conv, t->remap & 0xFFFFu, t->format);
}

/* ---- textures ------------------------------------------------------------ */

static rsx_be_format eng_texfmt(rsx_texfmt f)
{
    switch (f) {
    case RSX_TEXFMT_R8:              return RSX_BE_FMT_R8;
    case RSX_TEXFMT_R8G8:            return RSX_BE_FMT_R8G8;
    case RSX_TEXFMT_R8G8B8A8:        return RSX_BE_FMT_R8G8B8A8;
    case RSX_TEXFMT_BC1:             return RSX_BE_FMT_BC1;
    case RSX_TEXFMT_BC2:             return RSX_BE_FMT_BC2;
    case RSX_TEXFMT_BC3:             return RSX_BE_FMT_BC3;
    case RSX_TEXFMT_R16:             return RSX_BE_FMT_R16;
    case RSX_TEXFMT_R16G16:          return RSX_BE_FMT_R16G16;
    case RSX_TEXFMT_R16G16F:         return RSX_BE_FMT_R16G16F;
    case RSX_TEXFMT_R16G16B16A16F:   return RSX_BE_FMT_R16G16B16A16F;
    case RSX_TEXFMT_R32F:            return RSX_BE_FMT_R32F;
    case RSX_TEXFMT_R32G32B32A32F:   return RSX_BE_FMT_R32G32B32A32F;
    default:                         return RSX_BE_FMT_R8;
    }
}

/* How many guest bytes a texture occupies: the whole mip chain, times six for
 * a cube map. That is what the content hash has to cover, or a title
 * animating one face or one lower level keeps its stale upload. */
static u32 eng_texture_span(u32 fmt, u32 w, u32 h, u32 levels, u32 pitch, int cube)
{
    if (cube) return rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) * 6u;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    return lv[n - 1].offset + lv[n - 1].tl.face_bytes;
}

/* A 3D texture: each level is `depth` slices (halving with the level), one
 * face_bytes each -- consecutive for a linear image, one Morton block for a
 * swizzled one. */
static u32 eng_texture_span_3d(u32 fmt, u32 w, u32 h, u32 depth, u32 levels, u32 pitch)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    u32 total = 0, d = depth ? depth : 1u;
    for (u32 m = 0; m < n; m++) { total += lv[m].tl.face_bytes * d; if (d > 1) d >>= 1; }
    return total;
}

/* Slice z of a swizzled 3D level, de-interleaved into row-major rows of
 * w * bpp bytes, so the 2D decode can convert it as a linear image. */
static void eng_deswizzle_3d_slice(u8* dst, const u8* src, u32 w, u32 h, u32 d, u32 z, u32 bpp)
{
    u32 lw = 0, lh = 0, ld = 0;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    while ((1u << ld) < d) ld++;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            memcpy(dst + ((size_t)y * w + x) * bpp,
                   src + (size_t)rsx_swizzle_offset_3d(x, y, z, lw, lh, ld) * bpp, bpp);
}

/* One hash per cached texture per presented frame. Word-at-a-time FNV over
 * the whole span is deliberately cheap: this is a mutation detector, not a
 * content id (rsx_live_draw.c:2002-2026). */
static u64 eng_texture_content_hash(u32 location, u32 offset, u32 span,
                                    int* readable)
{
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    u64 hash = 1469598103934665603ull;
    u32 i = 0;
    for (; i + 8 <= span; i += 8) {
        u64 word;
        memcpy(&word, src + i, sizeof(word));
        hash ^= word;
        hash *= 1099511628211ull;
    }
    for (; i < span; i++) { hash ^= src[i]; hash *= 1099511628211ull; }
    *readable = 1;
    return hash;
}

/* The cheap per-frame change check: 64 bytes out of every 2 KB, plus the
 * last 64. A rewrite of the whole texture (a video frame, a UI redraw, a
 * streamed replacement) changes it at once; a small write between the
 * sampled blocks is left to the full hash, which every texture still gets
 * every ENG_TEXHASH_FULL_EVERY frames. */
#define ENG_TEXHASH_STRIDE      2048u
#define ENG_TEXHASH_FULL_EVERY  8u          /* a power of two */
#define ENG_TEXHASH_SMALL       16384u      /* at or below: full every frame */
static u64 eng_texture_sparse_hash(u32 location, u32 offset, u32 span,
                                   int* readable)
{
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    u64 hash = 1469598103934665603ull;
    for (u32 i = 0; i + 64 <= span; i += ENG_TEXHASH_STRIDE)
        for (u32 k = 0; k < 64; k += 8) {
            u64 word;
            memcpy(&word, src + i + k, sizeof(word));
            hash = (hash ^ word) * 1099511628211ull;
        }
    for (u32 i = span > 64 ? span - 64 : 0; i < span; i++)
        hash = (hash ^ src[i]) * 1099511628211ull;
    *readable = 1;
    return hash;
}

/* RSX_ENGINE_TEXLOG=1: one line per texture upload (new or re-uploaded after
 * a change), with the content hash of its guest bytes. Two loads of the same
 * scene should upload the same bytes at the same addresses; a texture whose
 * hash differs between them was read before it was all there. */
static void eng_texlog(const char* why, u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                       u32 levels, u64 hash)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_ENGINE_TEXLOG"); on = e && *e && *e != '0'; }
    if (on)
        fprintf(stderr, "[texlog] frame %u %s %u:0x%08X fmt 0x%02X %ux%u lv %u hash %016llx\n",
                g.frames, why, location, offset, fmt, w, h, levels, (unsigned long long)hash);
}

/* Whether a cached texture gets the full hash at this use: always when it
 * is small or under PS3RECOMP_ENG_TEXHASH_FULL=1 (the old behaviour, read
 * at engine init), otherwise once ENG_TEXHASH_FULL_EVERY frames have passed
 * since its last one. New entries start staggered by slot, so the full
 * hashes of a scene's textures spread over the frames instead of landing on
 * the same one. */
static int s_texhash_full_always;
static int eng_texture_full_rehash(u32 span, u32 last_full_frame)
{
    return s_texhash_full_always || span <= ENG_TEXHASH_SMALL ||
           (u32)(g.frames - last_full_frame) >= ENG_TEXHASH_FULL_EVERY;
}

static int eng_staging_reserve(u32 bytes)
{
    if (g.tex_staging_cap >= bytes) return 1;
    u8* n = (u8*)realloc(g.tex_staging, bytes);
    if (!n) return 0;
    g.tex_staging = n;
    g.tex_staging_cap = bytes;
    return 1;
}

/* Decode a guest texture out of guest memory and hand every face and level to
 * the backend. Returns the backend handle, or 0. `into`, when nonzero, is an
 * existing 2D texture of exactly this key to rewrite instead of creating one
 * (rsx_draw_backend.texture_upload_ordered). */
/* RSX_ENGINE_TEXDUMP=<dir>,<hex offset>: each upload of a texture at that
 * offset (either location), up to 8, saved as <dir>/tex<offset>_<n>.src (the
 * guest bytes, whole span) and .lvl0 (level 0 as decoded for the backend),
 * with the format, size, pitch, remap and row bytes in .txt. For telling bad
 * guest data from a bad decode. */
static char s_texdump_dir[512];
static u32 s_texdump_want;
static int eng_texdump_on(u32 offset)
{
    static int init;
    if (!init) {
        init = 1;
        const char* e = getenv("RSX_ENGINE_TEXDUMP");
        const char* c = e ? strrchr(e, ',') : NULL;
        if (c && c != e && (size_t)(c - e) < sizeof s_texdump_dir) {
            memcpy(s_texdump_dir, e, (size_t)(c - e));
            s_texdump_want = (u32)strtoul(c + 1, NULL, 16);
        }
    }
    return s_texdump_dir[0] && offset == s_texdump_want;
}

/* Which source a bind of the watched texture took (first 4 of each). */
static void eng_texdump_path(u32 offset, u32 unit, const char* path, int idx)
{
    static u32 seen[8];
    static const char* names[8];
    if (!eng_texdump_on(offset)) return;
    u32 k = 0;
    while (k < 8 && names[k] && names[k] != path) k++;
    if (k == 8) return;
    names[k] = path;
    if (seen[k]++ < 4)
        fprintf(stderr, "[texdump] frame %u unit %u %08X from %s %d\n",
                g.frames, unit, offset, path, idx);
}

static void eng_texdump(u32 location, u32 offset, u32 fmt, u32 w, u32 h, u32 pitch,
                        u32 remap, const u8* src, u32 span, const u8* lvl0,
                        u32 row_bytes, u32 rows)
{
    static u32 n;
    const char* dir = s_texdump_dir;
    if (!eng_texdump_on(offset) || n >= 8) return;
    char path[600];
    FILE* f;
    snprintf(path, sizeof path, "%s/tex%08X_%u.src", dir, offset, n);
    if ((f = fopen(path, "wb"))) { fwrite(src, 1, span, f); fclose(f); }
    snprintf(path, sizeof path, "%s/tex%08X_%u.lvl0", dir, offset, n);
    if ((f = fopen(path, "wb"))) { fwrite(lvl0, 1, (size_t)row_bytes * rows, f); fclose(f); }
    snprintf(path, sizeof path, "%s/tex%08X_%u.txt", dir, offset, n);
    if ((f = fopen(path, "w"))) {
        fprintf(f, "frame %u location %u fmt 0x%02X %ux%u pitch %u remap 0x%08X span %u "
                   "row_bytes %u rows %u argb_is_rgba %d\n", g.frames, location, fmt, w, h,
                pitch, remap, span, row_bytes, rows, rsx_texture_argb_is_rgba());
        fclose(f);
    }
    n++;
}

static u32 eng_texture_upload(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                              u32 levels, u32 pitch, int cube, u32 remap, u32 depth,
                              u32 into)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!nlv || !lv[0].tl.face_bytes) return 0;
    /* A volume: every slice of every level decoded and uploaded on its own.
     * inFAMOUS 2's occlusion volumes read an 8x8x8 cone LUT; uploaded as its
     * first slice and sampled in 2D it darkened whole boxes round every prop. */
    if (!into && depth > 1 && !cube && g.be->texture_create_3d && g.be->texture_upload_3d &&
        !lv[0].tl.compressed && lv[0].tl.bytes_per_texel) {
        const u32 span = eng_texture_span_3d(fmt, w, h, depth, levels, pitch);
        const u8* src = eng_guest_ptr(NULL, location, offset, span);
        if (!src) return 0;
        const u32 handle = g.be->texture_create_3d(g.be->user, eng_texfmt(lv[0].tl.fmt),
                                                   w, h, depth, nlv, remap, fmt);
        if (!handle) return 0;
        const u8* level_src = src;
        u32 d = depth;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            const u32 lin_bytes = tl->swizzled ? tl->row_bytes * tl->rows : 0u;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows + lin_bytes)) {
                g.be->texture_release(g.be->user, handle);
                return 0;
            }
            for (u32 z = 0; z < d; z++) {
                if (tl->swizzled) {
                    u8* lin = g.tex_staging + tl->dst_row_bytes * tl->rows;
                    eng_deswizzle_3d_slice(lin, level_src, lv[m].w, lv[m].h, d, z, tl->bytes_per_texel);
                    rsx_tex_layout ltl = *tl; ltl.swizzled = 0;
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes, lin, lv[m].w, lv[m].h,
                                       &ltl, rsx_texture_argb_is_rgba());
                } else {
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                                       level_src + (size_t)z * tl->face_bytes, lv[m].w, lv[m].h,
                                       tl, rsx_texture_argb_is_rgba());
                }
                g.be->texture_upload_3d(g.be->user, handle, z, m, lv[m].w, lv[m].h,
                                        g.tex_staging, tl->dst_row_bytes);
            }
            level_src += (size_t)tl->face_bytes * d;
            if (d > 1) d >>= 1;
        }
        return handle;
    }
    const u32 faces = cube ? 6u : 1u;
    const u32 face_stride = cube
        ? rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) : 0u;
    const u32 span = eng_texture_span(fmt, w, h, levels, pitch, cube);
    const u8* src = eng_guest_ptr(NULL, location, offset, span);
    if (!src) return 0;

    const u32 handle = into ? into
        : g.be->texture_create(g.be->user, eng_texfmt(lv[0].tl.fmt), w, h, nlv, faces, remap, fmt);
    if (!handle) return 0;

    for (u32 f = 0; f < faces; f++) {
        const u8* face = src + (size_t)f * face_stride;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows)) {
                if (!into) g.be->texture_release(g.be->user, handle);
                return 0;
            }
            rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                               face + lv[m].offset, lv[m].w, lv[m].h, tl,
                               rsx_texture_argb_is_rgba());
            if (f == 0 && m == 0)
                eng_texdump(location, offset, fmt, w, h, pitch, remap, src, span,
                            g.tex_staging, tl->dst_row_bytes, tl->rows);
            g.be->texture_upload(g.be->user, handle, f, m, lv[m].w, lv[m].h,
                                 g.tex_staging, tl->dst_row_bytes, tl->rows);
            if (s_fs.on > 0) { s_fs.uploads++; s_fs.upload_bytes += (u64)tl->dst_row_bytes * tl->rows; }
        }
    }
    return handle;
}

/* Write watch (vm_write_watch.h): a cached texture whose pages nobody wrote
 * since its last check is not read at all; one whose pages were written gets
 * the full hash. Every ENG_TEXHASH_WW_FULL_EVERY frames each texture is hashed
 * anyway, as insurance. RSX_ENGINE_TEXHASH_WW=0 keeps the sampled hashing;
 * RSX_ENGINE_WW_STATS=1 prints how the checks came out every 120 frames, also
 * by span (<= 2, 4, 8, 16, 32, 64 KB, larger); =2 adds the TSC ticks of each
 * check and, for spans up to 64 KB, of a full content hash of the same bytes
 * taken in place right after it (a cost measurement: that hash is thrown
 * away); =3 also times a GetWriteWatch without reset just before each check. */
#define ENG_TEXHASH_WW_FULL_EVERY 128u
#define ENG_WW_CLASSES 7
static vm_ww s_ww;
static struct {
    int on; u32 frame, n0, n1, nu;
    u32 n[ENG_WW_CLASSES][3];                     /* unchanged, written, unknown */
    unsigned long long cyc_check[ENG_WW_CLASSES][3], cyc_hash[ENG_WW_CLASSES], n_hash[ENG_WW_CLASSES];
    unsigned long long bytes[ENG_WW_CLASSES];
    unsigned long long cyc_query[ENG_WW_CLASSES][3];   /* =2: a GetWriteWatch without reset first */
    unsigned long long cyc_section, n_section;           /* the whole change check of a cached texture */
    u32 hashed_small;                                    /* RSX_ENGINE_TEXHASH_FULL_MAX: hashed instead */
} s_wwst = { -1 };
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
static u64 eng_ww_ticks(void) { return __rdtsc(); }
#else
static u64 eng_ww_ticks(void) { return 0; }
#endif
static u32 eng_ww_class(u32 span)
{
    u32 c = 0;
    while (c < ENG_WW_CLASSES - 1u && span > (2048u << c)) c++;
    return c;
}
static void eng_ww_stats_emit(void)
{
    const u32 f = g.frames - s_wwst.frame;
    fprintf(stderr, "[ww-stats] %u frames: unchanged %u written %u unknown %u; small ones hashed instead %.2f a frame;"
                    " the change checks of cached textures %.0f TSC ticks a frame (%.1f checks)%c",
            f, s_wwst.n0, s_wwst.n1, s_wwst.nu, (double)s_wwst.hashed_small / f,
            (double)s_wwst.cyc_section / f, (double)s_wwst.n_section / f, 10);
    static const char* const name[ENG_WW_CLASSES] = { "<=2K", "4K", "8K", "16K", "32K", "64K", ">64K" };
    for (u32 c = 0; c < ENG_WW_CLASSES; c++) {
        const u32 k = s_wwst.n[c][0] + s_wwst.n[c][1] + s_wwst.n[c][2];
        if (!k) continue;
        fprintf(stderr, "[ww-stats]   %-5s per frame: checks %.2f (unchanged %.2f written %.2f unknown %.2f),"
                        " mean span %.0f", name[c], (double)k / f, (double)s_wwst.n[c][0] / f,
                (double)s_wwst.n[c][1] / f, (double)s_wwst.n[c][2] / f, (double)s_wwst.bytes[c] / k);
        if (s_wwst.on > 1)
            fprintf(stderr, "; TSC per check %.0f (unchanged %.0f, written %.0f; a query without reset before it: %.0f, %.0f),"
                            " per full hash in place %.0f (%llu hashed)",
                    (double)(s_wwst.cyc_check[c][0] + s_wwst.cyc_check[c][1] + s_wwst.cyc_check[c][2]) / k,
                    s_wwst.n[c][0] ? (double)s_wwst.cyc_check[c][0] / s_wwst.n[c][0] : 0.0,
                    s_wwst.n[c][1] ? (double)s_wwst.cyc_check[c][1] / s_wwst.n[c][1] : 0.0,
                    s_wwst.n[c][0] ? (double)s_wwst.cyc_query[c][0] / s_wwst.n[c][0] : 0.0,
                    s_wwst.n[c][1] ? (double)s_wwst.cyc_query[c][1] / s_wwst.n[c][1] : 0.0,
                    s_wwst.n_hash[c] ? (double)s_wwst.cyc_hash[c] / s_wwst.n_hash[c] : 0.0,
                    s_wwst.n_hash[c]);
        fputc(10, stderr);
    }
    const int on = s_wwst.on;
    memset(&s_wwst, 0, sizeof s_wwst);
    s_wwst.on = on; s_wwst.frame = g.frames;
}
/* RSX_ENGINE_TEXHASH_FULL_MAX=<bytes> (read at engine init): a cached texture
 * whose span is at most that many bytes gets the full content hash at its
 * first use in each presented frame instead of a write-watch check, which is
 * a kernel call (~1.3-5 us; 9-18 us when its pages were written) where a full
 * hash of 32 KB takes ~4 us. The full hash is what decides after a "written"
 * answer, so the same changes are seen in the same frame. Unset/0: every
 * texture asks the watch, as before. RSX_ENGINE_TEXHASH_FULL_CHECK=1 asks the
 * watch as well and counts: written by the watch with the same hash (fine),
 * unwritten by the watch with a different hash (a finding; logged; not when
 * the stored hash is the made-up one of an upload after the engine's own
 * write, eng_textures_touch: those are counted apart). Counts in
 * rsx_draw_engine_texhash_stats and, in the check mode, the log every 600
 * presents. Control (test_engine_texhash_small.c): ENG_TEXHASH_FULL_SKIP takes
 * such a texture as unchanged without hashing it. */
static u32 s_texhash_full_max;
static int s_texhash_full_check;
static struct { u32 ww, hashed, written_same, findings, after_rewrite, while_hashing; } s_thst;

void rsx_draw_engine_texhash_stats(u32 out[4])
{
    out[0] = s_thst.ww; out[1] = s_thst.hashed; out[2] = s_thst.written_same; out[3] = s_thst.findings;
}

static int eng_tex_written(const u8* src, u32 span, u32* seq)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("RSX_ENGINE_TEXHASH_WW"); on = !(e && *e == '0');
        e = getenv("RSX_ENGINE_WW_STATS"); s_wwst.on = e && *e >= '1' && *e <= '3' ? *e - '0' : 0;
    }
    u64 tq = 0;
#ifdef _WIN32
    if (s_wwst.on > 2 && on && src && !s_guest_reader && src >= vm_base && s_ww.state > 0 && span) {
        /* The same pages queried without reset: no state changes, only its cost. */
        const uintptr_t a0 = (uintptr_t)src & ~(uintptr_t)4095u, a1 = ((uintptr_t)src + span + 4095u) & ~(uintptr_t)4095u;
        static void* qbuf[4096];
        ULONG_PTR qn = 4096; ULONG gran = 0;
        const u64 q0 = eng_ww_ticks();
        if (a1 - a0 <= (uintptr_t)4096u * 4096u) (void)GetWriteWatch(0, (void*)a0, a1 - a0, qbuf, &qn, &gran);
        tq = eng_ww_ticks() - q0;
    }
#endif
    const u64 t0 = s_wwst.on > 1 ? eng_ww_ticks() : 0;
    const int r = on && src && !s_guest_reader && src >= vm_base
        ? vm_ww_check(&s_ww, vm_base, (u32)(src - vm_base), span, seq) : -1;
    if (s_wwst.on) {
        const u32 c = eng_ww_class(span);
        const u32 o = r == 0 ? 0u : r > 0 ? 1u : 2u;
        if (s_wwst.on > 1) { s_wwst.cyc_check[c][o] += eng_ww_ticks() - t0; s_wwst.cyc_query[c][o] += tq; }
        s_wwst.n[c][o]++;
        s_wwst.bytes[c] += span;
        if (r == 0) s_wwst.n0++; else if (r > 0) s_wwst.n1++; else s_wwst.nu++;
        if (g.frames - s_wwst.frame >= 120u) eng_ww_stats_emit();
    }
    return r;
}

/* The cache slot for a texture unit's bytes, keyed on where they are and what
 * the registers say they are. An already-cached entry is re-hashed at most
 * once per presented frame and re-decoded when the guest changed it, which is
 * what makes an animated UI or a video texture update at all. A miss with the
 * cache full evicts the least recently used entry rather than returning
 * nothing: returning white "made the recovered orphanage render as flat
 * green/black geometry" (rsx_live_draw.c:2326-2334). */
static u32 eng_texture_slot(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                            u32 levels, u32 pitch, int cube, u32 remap, u32 depth)
{
    if (!w || !h || w > ENG_MAX_TEX_DIM || h > ENG_MAX_TEX_DIM) return 0;
    if (!depth) depth = 1;

    /* A scene binds the same few hundred textures every frame, and a linear
     * scan of the whole cache per bind averaged several hundred entries.
     * Remember where each key was last found; a remembered slot is used only
     * if its entry still matches, otherwise the scan runs as before. Keys are
     * unique in the cache, so the result is the same either way. */
    static u16 s_slot_memo[4096];
    const u32 memo = (offset >> 4 ^ offset >> 16 ^ fmt * 0x9E37u ^ w * 31u ^ h ^
                      location << 11) & 4095u;
#define ENG_TEXTURE_KEY_MATCHES(e) ((e)->location == location && (e)->offset == offset && \
        (e)->format == fmt && (e)->width == w && (e)->height == h && \
        (e)->pitch == pitch && (e)->remap == remap && \
        (e)->cubemap == (u32)(cube != 0) && (e)->depth == depth)
    eng_texture* hit = NULL;
    if (s_slot_memo[memo] < g.n_textures && ENG_TEXTURE_KEY_MATCHES(&g.textures[s_slot_memo[memo]])) {
        hit = &g.textures[s_slot_memo[memo]];
    } else {
        for (u32 i = 0; i < g.n_textures; i++)
            if (ENG_TEXTURE_KEY_MATCHES(&g.textures[i])) {
                hit = &g.textures[i];
                s_slot_memo[memo] = (u16)i;
                break;
            }
    }
#undef ENG_TEXTURE_KEY_MATCHES
    /* The span follows the key and the mip count, which the key lacks. */
    const u32 span = hit && hit->span && hit->span_levels == levels ? hit->span
        : depth > 1 ? eng_texture_span_3d(fmt, w, h, depth, levels, pitch)
                    : eng_texture_span(fmt, w, h, levels, pitch, cube);
    if (!span) return 0;
    if (hit) { hit->span = span; hit->span_levels = levels; }
    if (hit) {
        eng_texture* e = hit;
        /* RSX_ENGINE_TEXHASH_SKIP=1 (diagnostic): no change checks on cached
         * textures at all (dynamic ones go stale): what the checks cost. */
        static int s_hskip = -1;
        if (s_hskip < 0) { const char* ev = getenv("RSX_ENGINE_TEXHASH_SKIP"); s_hskip = ev && *ev == '1'; }
        if (e->handle && e->last_hash_frame != g.frames && !s_hskip) {
            /* Every cached texture used to be hashed in full every frame;
             * in a big scene that is hundreds of MB a second for the few
             * that change. Now the sparse check every frame, and the full
             * hash when it differs, when this entry's turn has come, for a
             * small texture, or after a write the engine saw. */
            int readable = 0;
            u64 hash = e->content_hash;
            const u64 sec0 = s_wwst.on > 0 ? eng_ww_ticks() : 0;   /* RSX_ENGINE_WW_STATS */
            /* RSX_ENGINE_TEXHASH_FULL_MAX: a small one is hashed in full
             * instead of asking the write watch. */
            int written, ww_chk = -2;              /* -2: the watch was not asked beside it */
            if (span <= s_texhash_full_max) {
                s_thst.hashed++;
                if (s_wwst.on > 0) s_wwst.hashed_small++;
                if (s_texhash_full_check)
                    ww_chk = eng_tex_written(eng_guest_ptr(NULL, location, offset, span), span, &e->ww_seq);
#ifdef ENG_TEXHASH_FULL_SKIP
                written = 0;
#else
                written = 1;
#endif
            } else {
                s_thst.ww++;
                written = eng_tex_written(eng_guest_ptr(NULL, location, offset, span), span, &e->ww_seq);
            }
            written |= e->rewritten ? 1 : 0;
            if (s_wwst.on > 1 && span <= 65536u) {   /* RSX_ENGINE_WW_STATS=2: the hash's cost, in place */
                const u32 c = eng_ww_class(span);
                int rd = 0;
                const u64 t0 = eng_ww_ticks();
                (void)eng_texture_content_hash(location, offset, span, &rd);
                s_wwst.cyc_hash[c] += eng_ww_ticks() - t0;
                s_wwst.n_hash[c]++;
            }
            if (written == 0 && (u32)(g.frames - e->last_full_frame) < ENG_TEXHASH_WW_FULL_EVERY) {
                e->last_hash_frame = g.frames;   /* unchanged: no bytes read */
                e->last_use_serial = ++g.texture_use_serial;
                if (s_wwst.on > 0) { s_wwst.cyc_section += eng_ww_ticks() - sec0; s_wwst.n_section++; }
                return e->handle;
            }
            const u64 sparse = written >= 0 ? e->sparse_hash
                : eng_texture_sparse_hash(location, offset, span, &readable);
            if (written >= 0) readable = 1;
            /* The engine just stored a surface or depth target over these
             * bytes: they are new, so upload without hashing them all. The
             * stored hash becomes unknown and the next ordinary check
             * re-uploads once rather than miss a change. */
            const int from_rewrite = e->rewritten && readable;
            if (from_rewrite) {
                hash = ~e->content_hash;
                e->rewritten = 0;
            } else if (readable && (written >= 0 || sparse != e->sparse_hash ||
                             eng_texture_full_rehash(span, e->last_full_frame))) {
                hash = eng_texture_content_hash(location, offset, span, &readable);
                e->last_full_frame = g.frames;
                if (ww_chk >= 0 && readable) {     /* RSX_ENGINE_TEXHASH_FULL_CHECK */
                    const int differs = hash != e->content_hash;
                    if (ww_chk > 0 && !differs) s_thst.written_same++;
                    /* The stored hash is the made-up one of an upload after the
                     * engine's own write (just below): differing is expected. */
                    if (ww_chk == 0 && differs && e->hash_unknown) {
                        s_thst.after_rewrite++;
                        static u32 said;
                        if (PS3_LOG_FIRST(said, 4))
                            fprintf(stderr, "[rsx engine] texture hash: %u:0x%08X (%u bytes) uploaded again after the"
                                            " engine's own write (frame %u; expected)\n", location, offset, span, g.frames);
                    }
                    if (ww_chk == 0 && differs && !e->hash_unknown) {
                        /* Asked again: a guest thread that wrote between the
                         * check and the hash left its write for this one. */
                        const int again = eng_tex_written(eng_guest_ptr(NULL, location, offset, span),
                                                          span, &e->ww_seq);
                        if (again > 0) s_thst.while_hashing++; else s_thst.findings++;
                        static u32 said;
                        if (PS3_LOG_FIRST(said, 16))
                            fprintf(stderr, "[rsx engine] texture hash: %u:0x%08X (%u bytes) changed where the"
                                            " write watch saw no write (frame %u); asked again: %s\n", location,
                                    offset, span, g.frames, again > 0 ? "written (while hashing)" : "still none");
                    }
                }
            }
            if (readable) e->sparse_hash = sparse;
            e->last_hash_frame = g.frames;
            if (readable && hash != e->content_hash) {
                /* In place when the backend orders the upload after the draws
                 * that sampled the old bytes; a volume keeps create-and-swap,
                 * and so does a different mip count (the key does not hold it,
                 * and the levels to upload would not all exist). */
                const u32 into = (g.be->texture_upload_ordered && depth <= 1 &&
                                  e->levels == levels) ? e->handle : 0u;
                const u32 fresh = eng_texture_upload(location, offset, fmt, w, h,
                                                     levels, pitch, cube, remap, depth, into);
                if (fresh && !into) {
                    g.be->texture_release(g.be->user, e->handle);
                    e->handle = fresh;
                    e->levels = levels;
                }
                if (fresh) e->content_hash = hash;
                if (fresh) e->hash_unknown = from_rewrite;
                if (fresh) eng_texlog("re", location, offset, fmt, w, h, levels, hash);
            }
            if (s_wwst.on > 0) { s_wwst.cyc_section += eng_ww_ticks() - sec0; s_wwst.n_section++; }
        }
        e->last_use_serial = ++g.texture_use_serial;
        return e->handle;
    }

    u32 index;
    u32 evicted = 0;
    if (g.n_textures < ENG_MAX_TEXTURES) {
        index = g.n_textures++;
    } else {
        index = 0;
        for (u32 i = 1; i < g.n_textures; i++)
            if (g.textures[i].last_use_serial < g.textures[index].last_use_serial)
                index = i;
        evicted = g.textures[index].handle;
    }

    eng_texture e;
    memset(&e, 0, sizeof(e));
    e.location = location; e.offset = offset; e.format = fmt;
    e.width = w; e.height = h; e.pitch = pitch;
    e.remap = remap; e.cubemap = (u32)(cube != 0); e.depth = depth; e.levels = levels;
    e.span = span; e.span_levels = levels;
    e.last_hash_frame = g.frames;
    e.last_full_frame = g.frames - (index & (ENG_TEXHASH_FULL_EVERY - 1u));
    e.last_use_serial = ++g.texture_use_serial;
    { int readable = 0;
      if (span > s_texhash_full_max || s_texhash_full_check)   /* a small one is hashed instead */
          (void)eng_tex_written(eng_guest_ptr(NULL, location, offset, span), span, &e.ww_seq);
      e.content_hash = eng_texture_content_hash(location, offset, span, &readable);
      e.sparse_hash = eng_texture_sparse_hash(location, offset, span, &readable); }
    e.handle = eng_texture_upload(location, offset, fmt, w, h, levels, pitch,
                                  cube, remap, depth, 0u);
    if (e.handle) eng_texlog("new", location, offset, fmt, w, h, levels, e.content_hash);
    if (e.handle && evicted) g.be->texture_release(g.be->user, evicted);
    if (e.handle || !evicted) g.textures[index] = e;
    return e.handle;
}

/* ---- surfaces read through guest memory --------------------------------- */

/* A texture may name a surface's bytes in a format the surface was not
 * rendered in: a deferred renderer reads its D24S8 depth buffer as A8R8G8B8
 * to rebuild positions, samples its Z16 shadow map as DEPTH16, and reads back
 * as X32_FLOAT a float it packed into an RGBA8 target. On RSX that is only
 * memory. Here the surface is stored into guest memory in its own layout --
 * the bytes RSX would have left there -- and the texture is then decoded from
 * guest memory like any other, so every format the decoder knows reads them
 * the way RSX would. A surface is stored at most once per write to it. */

/* Re-hash, on their next use rather than next frame, the cached textures that
 * start inside [offset, offset + bytes): their bytes changed within this one. */
static void eng_textures_touch(u32 location, u32 offset, u32 bytes)
{
    for (u32 i = 0; i < g.n_textures; i++) {
        eng_texture* e = &g.textures[i];
        if (e->location == location && e->offset >= offset && e->offset - offset < bytes) {
            e->last_hash_frame = g.frames - 1u;
            e->last_full_frame = g.frames - ENG_TEXHASH_FULL_EVERY;   /* hash it all */
            e->rewritten = 1;
        }
    }
}

/* Formats that read an RGBA8 surface's 32-bit pixels as something else: the
 * host image cannot be sampled as them, the guest bytes can. */
static int eng_format_reinterprets_rgba8(u32 base_fmt)
{
    switch (base_fmt) {
    case RSX_TEX_FMT_DEPTH24_D8:
    case 0x91u:     /* DEPTH24_D8_FLOAT */
    case 0x92u:     /* DEPTH16          */
    case 0x93u:     /* DEPTH16_FLOAT    */
    case 0x95u:     /* Y16_X16          */
    case 0x9Cu:     /* X32_FLOAT        */
    case 0x9Fu:     /* Y16_X16_FLOAT    */
        return 1;
    default:
        return 0;
    }
}

/* Store a colour surface into guest memory, A,R,G,B per pixel at its own
 * pitch. Returns 0 when it cannot, and the caller samples as before. */
static int eng_surface_to_guest(u32 slot, int cause)
{
    eng_surface* s = &g.surfaces[slot];
    if (!s->guest_dirty) return 1;
    if (s->fmt != RSX_BE_FMT_R8G8B8A8 || s->pitch < s->w * 4u || !g.be->readback)
        return 0;
    const u64 t0 = eng_rb_on() ? eng_now_us() : 0;
    ENG_LOCK();
    eng_guest_read(s->location, s->offset, s->pitch, s->w, s->h, 1);
    ENG_UNLOCK();
    if (t0) eng_rb_add(cause, t0);
    s->guest_dirty = 0;
    eng_textures_touch(s->location, s->offset, s->pitch * s->h);
    return 1;
}

/* PS3RECOMP_ENG_WRITE_COLOR: RPCS3's "Write Color Buffers", so the CPU, the
 * SPUs and any texture fetch that does not resolve to a surface read what the
 * GPU rendered. WipEout HD needs it: its auto-exposure reads back a 160x90
 * luminance target (black without it: the frame is pushed up to 4x), and a
 * track's reflection map is sampled from inside a render target.
 *   2  as RPCS3: every colour target, stored when the guest touches it (the
 *      block above eng_guest_ptr). Elsewhere than Windows: stored at fences.
 *   1  eager, main memory only: dirty targets in main memory are stored at
 *      each point the guest can observe the GPU having got that far -- a
 *      semaphore release, a reference update, a flip
 *      (rsx_draw_engine_guest_fence) -- with one GPU wait for the lot.
 * Off by default. */
static int eng_color_storable(const eng_surface* s)
{
    const u32 bpp = eng_transfer_bpp(s->fmt);
    return s->guest_dirty && s->handle && bpp && s->pitch >= s->w * bpp &&
           (s_write_color > 1 || s->location == RSX_LOCATION_MAIN);
}

void rsx_draw_engine_guest_fence(void)
{
    if (!s_write_color || s_wc_lazy || !g.ready) return;
    const u64 t0 = eng_rb_on() ? eng_now_us() : 0;
    ENG_LOCK();
    int synced = 0;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        eng_surface* s = &g.surfaces[i];
        if (!eng_color_storable(s)) continue;
        if (!synced) { eng_sync_guest(); synced = 1; }
        /* eng_guest_read counts 32-bit pixels per row. */
        eng_guest_read(s->location, s->offset, s->pitch,
                       s->w * eng_transfer_bpp(s->fmt) / 4u, s->h, 0);
        s->guest_dirty = 0;
        eng_textures_touch(s->location, s->offset, s->pitch * s->h);
    }
    ENG_UNLOCK();
    if (t0 && synced) eng_rb_add(RB_FENCE, t0);
}

#ifdef _WIN32
static void eng_wc_protect(uintptr_t lo, uintptr_t hi, int lock)
{
    rsx_wc_protect_pages(lo, hi, lock);   /* commits reserved pages first: rsx_wc_protect.h */
}
#else
static void eng_wc_protect(uintptr_t lo, uintptr_t hi, int lock) { (void)lo; (void)hi; (void)lock; }
#endif

/* Protect a target's pages: it was just drawn into. */
static void eng_wc_lock(u32 slot)
{
    const eng_surface* s = &g.surfaces[slot];
    if (s_wc[slot].locked || !s->pitch || !s->h) return;
    const u8* p = eng_guest_ptr_raw(s->location, s->offset, s->pitch * s->h);
    if (!p) return;
    const uintptr_t lo = (uintptr_t)p & ~(uintptr_t)4095u;
    const uintptr_t hi = ((uintptr_t)p + (uintptr_t)s->pitch * s->h + 4095u) & ~(uintptr_t)4095u;
    s_wc[slot].lo = lo;
    s_wc[slot].hi = hi;
    s_wc[slot].locked = 1;
#ifndef ENG_WC_MASK_STALE                /* control: test_write_color_engine_read */
    s_wc_mask |= 1ull << slot;
#endif
#ifndef ENG_WC_CHUNK_STALE               /* control: test_write_color_engine_read */
    eng_wc_count(lo, hi, 1);
#endif
    s_wc[slot].epoch++;
    InterlockedIncrement(&s_wc_count);
    eng_wc_protect(lo, hi, 1);
}

/* Unprotect a target's pages, keeping any other protected target's. */
static void eng_wc_unlock(u32 slot)
{
    if (!s_wc[slot].locked) return;
    const uintptr_t lo = s_wc[slot].lo, hi = s_wc[slot].hi;
    s_wc[slot].lo = s_wc[slot].hi = 0;
    s_wc[slot].locked = 0;
    s_wc_mask &= ~(1ull << slot);
#ifndef ENG_WC_CHUNK_STALE
    eng_wc_count(lo, hi, 0);
#endif
    s_wc[slot].epoch++;
    InterlockedDecrement(&s_wc_count);
    eng_wc_protect(lo, hi, 0);
    for (u32 j = 0; j < ENG_MAX_SURFACES; j++)
        if (s_wc[j].locked && s_wc[j].lo < hi && s_wc[j].hi > lo)
            eng_wc_protect(s_wc[j].lo, s_wc[j].hi, 1);
}

/* Store a protected target into guest memory and unprotect it. Targets
 * sharing its pages go first, so the store itself never faults. */
static void eng_wc_flush(u32 slot)
{
    if (!s_wc[slot].locked) return;
    const uintptr_t lo = s_wc[slot].lo, hi = s_wc[slot].hi;
#ifdef _WIN32
    { static int chk = -1;
      if (chk < 0) { const char* e = getenv("RSX_ENGINE_WC_CHECK"); chk = e && *e && *e != '0'; }
      if (chk) {
          MEMORY_BASIC_INFORMATION mbi;
          for (uintptr_t a = lo; a < hi; a += mbi.RegionSize) {
              if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) break;
              if (!(mbi.Protect & PAGE_NOACCESS))
                  fprintf(stderr, "[wc check] frame %u surface %u 0x%08X: %p+0x%zx is 0x%lX, not NOACCESS\n",
                          g.frames, slot, g.surfaces[slot].offset, mbi.BaseAddress,
                          (size_t)mbi.RegionSize, (unsigned long)mbi.Protect);
          }
      } }
#endif
    eng_wc_unlock(slot);
    for (u32 j = 0; j < ENG_MAX_SURFACES; j++)
        if (s_wc[j].locked && s_wc[j].lo < hi && s_wc[j].hi > lo) eng_wc_flush(j);
    eng_surface* s = &g.surfaces[slot];
    if (!eng_color_storable(s) || s_wc[slot].newer) return;
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] wc flush frame %u surface %u 0x%08X..0x%08X %ux%u pitch %u"
                        " dirty %d\n", g.frames, slot, s->offset, s->offset + s->pitch * s->h,
                s->w, s->h, s->pitch, s->guest_dirty);
    eng_sync_guest();
    eng_guest_read(s->location, s->offset, s->pitch, s->w * eng_transfer_bpp(s->fmt) / 4u, s->h, 0);
    s->guest_dirty = 0;
    eng_textures_touch(s->location, s->offset, s->pitch * s->h);
}

/* The engine is about to touch these guest bytes. The locked slots in order,
 * the mask read again after each flush (it unlocks the targets sharing the
 * pages too): every guest read asks this, and most slots are not locked. */
static void eng_wc_prepare(uintptr_t p, u32 bytes)
{
    {
        const uintptr_t a = p >> 16, b = (p + bytes - 1u) >> 16;
        int meets = b - a >= 65536u;
        for (uintptr_t c = a; c <= b && !meets; c++) meets = s_wc_chunk[c & 0xFFFFu] != 0;
        if (!meets) return;
    }
    for (u64 m = s_wc_mask; m; ) {
        const u32 j = (u32)__builtin_ctzll(m);
        if (s_wc[j].lo < p + bytes && s_wc[j].hi > p) {
            const u64 t0 = eng_rb_on() ? eng_now_us() : 0;
            eng_wc_flush(j);
            if (t0) eng_rb_add(RB_WC_FIFO, t0);
        }
        m = s_wc_mask & ~((2ull << j) - 1u);
    }
}

/* Binding a target the guest wrote while protected: load memory into it. */
static void eng_wc_reload(u32 slot)
{
    if (!s_wc[slot].newer) return;
    s_wc[slot].newer = 0;
    const eng_surface* s = &g.surfaces[slot];
    eng_guest_wrote(s->location, s->offset, s->pitch, s->w, s->h);
}

#ifdef _WIN32
/* A guest or host access to [lo, hi) of protected target bytes: store each
 * target there and unprotect it; a write also makes guest memory the newer
 * copy. Nonzero when a target held part of the range. */
static int eng_wc_resolve_async(uintptr_t lo, uintptr_t hi, int write, const char* why);

static int eng_wc_resolve(uintptr_t lo, uintptr_t hi, int write, const char* why)
{
    int hit = 0;
    for (u32 j = 0; j < ENG_MAX_SURFACES && !hit; j++) hit = lo < s_wc[j].hi && hi > s_wc[j].lo;
    if (!hit) return 0;
    const u64 t0 = eng_rb_on() ? eng_now_us() : 0;
    if (eng_wc_resolve_async(lo, hi, write, why)) {
        if (t0) eng_rb_add(GetCurrentThreadId() == s_rb.fifo_tid ? RB_WC_FIFO : RB_WC_OTHER, t0);
        return 1;
    }
    ENG_LOCK();
    for (u32 j = 0; j < ENG_MAX_SURFACES; j++)
        if (s_wc[j].locked && lo < s_wc[j].hi && hi > s_wc[j].lo) {
            if (eng_coherence_log())
                fprintf(stderr, "[rsx engine] wc %s frame %u %s host %p surface %u 0x%08X thread %lu\n",
                        why, g.frames, write ? "write" : "read", (void*)lo, j, g.surfaces[j].offset,
                        GetCurrentThreadId());
            eng_wc_flush(j);
            if (write) s_wc[j].newer = 1;
        }
    LeaveCriticalSection(&s_eng_cs);
    if (t0) eng_rb_add(GetCurrentThreadId() == s_rb.fifo_tid ? RB_WC_FIFO : RB_WC_OTHER, t0);
    return 1;
}

/* eng_wc_resolve for a thread that does not hold the engine: the copies are
 * submitted under the lock, waited for without it (the FIFO thread keeps
 * recording; it waited ~2 ms a frame behind WipEout HD's exposure readback),
 * and stored under it again. A target locked or unlocked meanwhile (its
 * epoch moved) means another path stored or re-protected it: start over.
 * 0 when the backend cannot, and the caller flushes as before.
 * RSX_ENGINE_WC_ASYNC=0 turns it off. */
static int eng_wc_resolve_async(uintptr_t lo, uintptr_t hi, int write, const char* why)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_ENGINE_WC_ASYNC"); on = !(e && *e == '0'); }
    if (!on || !g.be->readback_begin || !g.be->readback_wait ||
        (DWORD)(uintptr_t)s_eng_cs.OwningThread == GetCurrentThreadId())
        return 0;
    for (int attempt = 0; attempt < 4; attempt++) {
        u8 in[ENG_MAX_SURFACES] = { 0 };
        u8 hit[ENG_MAX_SURFACES] = { 0 };
        u32 epoch[ENG_MAX_SURFACES];
        eng_read_plan plan[ENG_MAX_SURFACES];
        u32 ticket[ENG_MAX_SURFACES] = { 0 };
        u8* rows[ENG_MAX_SURFACES] = { 0 };
        u64 serial[ENG_MAX_SURFACES];
        int any = 0, failed = 0;
        ENG_LOCK();
        /* The targets holding the range, and every target sharing their
         * pages: those unprotect together. */
        for (u32 j = 0; j < ENG_MAX_SURFACES; j++)
            if (s_wc[j].locked && lo < s_wc[j].hi && hi > s_wc[j].lo) in[j] = hit[j] = 1, any = 1;
        if (!any) { LeaveCriticalSection(&s_eng_cs); return 1; }
        for (int grew = 1; grew; ) {
            grew = 0;
            for (u32 j = 0; j < ENG_MAX_SURFACES; j++) {
                if (!in[j]) continue;
                for (u32 k = 0; k < ENG_MAX_SURFACES; k++)
                    if (!in[k] && s_wc[k].locked && s_wc[k].lo < s_wc[j].hi && s_wc[k].hi > s_wc[j].lo)
                        in[k] = 1, grew = 1;
            }
        }
        /* RSX_ENGINE_WC_NOWAIT=1, a diagnostic: unprotect without the copy, so the
         * reader sees stale guest memory. Bounds what the wait costs a frame. */
        static int nowait = -1;
        if (nowait < 0) { const char* e = getenv("RSX_ENGINE_WC_NOWAIT"); nowait = e && *e == '1'; }
        if (nowait) {
            for (u32 j = 0; j < ENG_MAX_SURFACES; j++) {
                if (!in[j]) continue;
                eng_wc_unlock(j);
                if (write && hit[j]) s_wc[j].newer = 1;
            }
            LeaveCriticalSection(&s_eng_cs);
            return 1;
        }
        for (u32 j = 0; j < ENG_MAX_SURFACES && !failed; j++) {
            if (!in[j]) continue;
            epoch[j] = s_wc[j].epoch;
            eng_surface* s = &g.surfaces[j];
            serial[j] = s->color_serial;
            if (!eng_color_storable(s) || s_wc[j].newer ||
                !eng_guest_read_plan(s->location, s->offset, s->pitch,
                                     s->w * eng_transfer_bpp(s->fmt) / 4u, s->h, &plan[j]))
                continue;
            ticket[j] = g.be->readback_begin(g.be->user, s->handle, plan[j].x, plan[j].y,
                                             plan[j].n, plan[j].h);
            if (!ticket[j]) failed = 1;
        }
        LeaveCriticalSection(&s_eng_cs);
        for (u32 j = 0; j < ENG_MAX_SURFACES; j++) {
            if (!ticket[j]) continue;
            rows[j] = failed ? NULL : (u8*)malloc((size_t)plan[j].n * plan[j].bpp * plan[j].h);
            g.be->readback_wait(g.be->user, ticket[j], rows[j], plan[j].n * plan[j].bpp);
        }
        if (failed) {
            for (u32 j = 0; j < ENG_MAX_SURFACES; j++) free(rows[j]);
            return 0;
        }
        ENG_LOCK();
        int moved = 0;
        for (u32 j = 0; j < ENG_MAX_SURFACES; j++)
            if (in[j] && s_wc[j].epoch != epoch[j]) moved = 1;
        if (!moved) {
            for (u32 j = 0; j < ENG_MAX_SURFACES; j++) if (in[j]) eng_wc_unlock(j);
            for (u32 j = 0; j < ENG_MAX_SURFACES; j++) {
                if (!in[j]) continue;
                eng_surface* s = &g.surfaces[j];
                if (eng_coherence_log())
                    fprintf(stderr, "[rsx engine] wc %s frame %u %s host %p surface %u 0x%08X thread %lu"
                                    " (async)\n", why, g.frames, write ? "write" : "read", (void*)lo, j,
                            s->offset, GetCurrentThreadId());
                if (rows[j]) {
                    eng_guest_read_store(&plan[j], rows[j]);
                    /* Drawn into since the copy: guest memory has the copy's
                     * moment, the next draw protects it again. */
                    if (s->color_serial == serial[j]) s->guest_dirty = 0;
                    eng_textures_touch(s->location, s->offset, s->pitch * s->h);
                }
                if (write && hit[j]) s_wc[j].newer = 1;
            }
        }
        LeaveCriticalSection(&s_eng_cs);
        for (u32 j = 0; j < ENG_MAX_SURFACES; j++) free(rows[j]);
        if (!moved) return 1;
    }
    return 0;
}

static LONG CALLBACK eng_wc_fault(EXCEPTION_POINTERS* x)
{
    const EXCEPTION_RECORD* r = x->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || !s_wc_count)
        return EXCEPTION_CONTINUE_SEARCH;
    const ULONG_PTR kind = r->ExceptionInformation[0];   /* 0 read, 1 write, 8 execute */
    const uintptr_t a = (uintptr_t)r->ExceptionInformation[1];
    if (kind > 1) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t t0 = ps3_trace_begin();
    const int ok = eng_wc_resolve(a, a + 1, kind == 1, "fault");
    if (ok) ps3_trace_end(t0, PS3_TR_PPU_WCB_FAULT, (uint32_t)(a - (uintptr_t)vm_base), (uint32_t)kind);
    if (!ok) return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_CONTINUE_EXECUTION;   /* unprotected now (or by a racing flush) */
}

/* The runtime's check-first paths (SPU DMA) ask before touching a protected
 * page instead of faulting into it: g_vm_protect_resolve. */
extern int (*g_vm_protect_resolve)(void* host, unsigned long long bytes, int write);
static int eng_wc_resolve_hook(void* host, unsigned long long bytes, int write)
{
    if (!s_wc_count || !bytes) return 0;
    return eng_wc_resolve((uintptr_t)host, (uintptr_t)host + (uintptr_t)bytes, write, "dma");
}
#endif

static float* s_depth_rows;
static u32 s_depth_cap;

/* One row of depth values, clamped to [0, 1] (NaN to 0), quantized and stored
 * big-endian: Z16 as 16 bits, Z24S8 as 24 bits of depth and a zero stencil
 * byte. The format test is hoisted out of the pixel loops and the clamps are
 * selects, so both loops vectorize; a large depth target can be read back
 * several times a frame. */
static void eng_depth_row_to_guest(u8* dst, const float* src, u32 w, u32 bpp)
{
    if (bpp == 2u) {
        for (u32 c = 0; c < w; c++) {
            float d = src[c];
            d = d > 0.0f ? d : 0.0f;
            d = d < 1.0f ? d : 1.0f;
            /* Exactly round(d * 0xFFFF), as depth_as_color takes it: in
             * float the product rounds first and a value within 0.002 of a
             * half could go the other way. */
            const u32 v = (u32)((double)d * 65535.0 + 0.5);
            dst[2u * c] = (u8)(v >> 8); dst[2u * c + 1u] = (u8)v;
        }
        return;
    }
    for (u32 c = 0; c < w; c++) {
        float d = src[c];
        d = d > 0.0f ? d : 0.0f;
        d = d < 1.0f ? d : 1.0f;
        /* Float32 rounding at this magnitude can turn depth 1 into
         * 0x1000000. Quantize in double before storing the 24-bit value. */
        const u32 v = (u32)((double)d * 16777215.0 + 0.5);
        dst[4u * c] = (u8)(v >> 16); dst[4u * c + 1u] = (u8)(v >> 8);
        dst[4u * c + 2u] = (u8)v; dst[4u * c + 3u] = 0;
    }
}

/* Store a depth target into guest memory as its zeta format lays it out:
 * Z16 as one big-endian 16-bit value, Z24S8 as a big-endian word with the
 * depth in the top 24 bits. The stencil byte is written as 0: the host depth
 * target keeps no stencil to copy. Returns 0 when it cannot. */
static int eng_zdepth_to_guest(u32 slot)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->guest_dirty) return 1;
    if (!g.be->depth_readback || !z->handle) return 0;
    const u32 bpp = (z->zfmt == 1u) ? 2u : 4u;      /* SURFACE_FORMAT Z16 = 1 */
    const u32 w = z->used_w < z->w ? z->used_w : z->w;
    const u32 h = z->used_h < z->h ? z->used_h : z->h;
    if (!w || !h || z->pitch < w * bpp) return 0;
    if (s_depth_cap < w * h) {
        float* n = (float*)realloc(s_depth_rows, (size_t)w * h * sizeof(float));
        if (!n) return 0;
        s_depth_rows = n;
        s_depth_cap = w * h;
    }
    const u64 t0 = eng_rb_on() ? eng_now_us() : 0;
    eng_sync_guest();
    if (g.be->depth_readback(g.be->user, z->handle, 0, 0, w, h, s_depth_rows,
                             w * (u32)sizeof(float)) != 0)
        return 0;
    eng_fs_readback((u64)w * h * sizeof(float));
    for (u32 r = 0; r < h; r++) {
        u8* dst = (u8*)eng_guest_ptr(NULL, z->location, z->offset + r * z->pitch, w * bpp);
        if (!dst) return 0;
        eng_depth_row_to_guest(dst, s_depth_rows + (size_t)r * w, w, bpp);
    }
    z->guest_dirty = 0;
    eng_textures_touch(z->location, z->offset, z->pitch * h);
    if (t0) eng_rb_add(RB_ZGUEST, t0);
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] depth 0x%08X (%s, pitch %u) %ux%u stored to guest memory\n",
                z->offset, bpp == 2u ? "Z16" : "Z24S8", z->pitch, w, h);
    return 1;
}

/* A depth write or clear through the current zeta, recorded with what the
 * guest-memory copy needs to lay it out. */
static void eng_zdepth_wrote(u32 slot, const rsx_dsp_surface* sf)
{
    eng_zdepth* z = &g.zdepths[slot];
    z->depth_serial = ++g.write_serial;
    z->guest_dirty = 1;
    z->zfmt = sf->depth_format;
    z->pitch = sf->zeta_pitch;
    z->used_w = sf->clip_w ? sf->clip_w : g.width;
    z->used_h = sf->clip_h ? sf->clip_h : g.height;
}

static void eng_surfaces_wrote(const u32* targets, u32 n_targets)
{
    const u64 serial = ++g.write_serial;
    for (u32 i = 0; i < n_targets; i++) {
        if (eng_texdump_on(g.surfaces[targets[i]].offset)) {
            static u32 nlog;
            if (nlog++ < 6)
                fprintf(stderr, "[texdump] frame %u surface %u written (serial %llu, %u targets,"
                                " first 0x%08X)\n", g.frames, targets[i],
                        (unsigned long long)serial, n_targets, g.surfaces[targets[0]].offset);
        }
        g.surfaces[targets[i]].color_serial = serial;
        g.surfaces[targets[i]].guest_dirty = 1;
        if (s_wc_lazy) eng_wc_lock(targets[i]);
    }
}

/* A colour target at the zeta's address: RPCS3 keeps one of the two for a
 * draw (RSXGraphEngine.cpp get_framebuffer_layout, default aliasing bias).
 * When the draw uses the zeta and tests depth or stencil, or writes depth
 * and no colour, the colour target is left out; WipEout HD names each Z16
 * shadow cascade as its colour target too and ends the cascade with a
 * colour-only draw that still tests depth, which otherwise made the colour
 * copy the newest and its bytes the shadow map. Bit i: target i left out
 * (its writes masked, not marked written). */
static u32 eng_alias_dropped(const rsx_be_render_state* rs, const rsx_dsp_surface* sf,
                             const u32* targets, u32 n_targets)
{
    const int stencil = rs->stencil_enable && sf->depth_format == 2u;     /* Z24S8 */
    const int z_free = rs->depth_test && !rs->depth_write &&
                       (rs->depth_func == 0x200u || rs->depth_func == 0x207u);   /* NEVER, ALWAYS */
    if (!stencil && !(rs->depth_test && !z_free) && !rs->depth_bounds_test) return 0;
    const int z_write = (rs->depth_test && rs->depth_write) || stencil;
    u32 drop = 0;
    for (u32 i = 0; i < n_targets; i++) {
        const eng_surface* s = &g.surfaces[targets[i]];
        if (s->location != sf->zeta_location || s->offset != sf->zeta_offset) continue;
        const int c_write = i ? 1 : rs->color_mask != 0;
        if (rs->depth_test || stencil || (!c_write && z_write)) drop |= 1u << i;
    }
    return drop;
}

/* SET_TEXTURE_FILTER's min field is [18:16] (1 NEAREST, 2 LINEAR, then 3..6,
 * the four combinations of a nearest/linear minification with a
 * nearest/linear mip filter) and mag [26:24]; SET_TEXTURE_CONTROL0 carries
 * max LOD at [18:7] and min LOD at [30:19], both 4.8 fixed point. The LOD
 * bias, SET_TEXTURE_FILTER [12:0], is signed 4.8 (rsx_be_lod_bias) and goes to
 * the backend in lod_bias. WipEout HD sets -1.5 on most of a race's texture
 * binds (filter 0x02063E80); left at 0 they were sampled 1.5 mip levels
 * softer than the game asks. After the White Knight Chronicles II port, patch
 * 0079 (MIT). RSX_ENGINE_LOD_BIAS=0 leaves it at 0, the old sampling.
 * RSX_LOD_BIAS_CONTROL drops it, for test_engine_lod_bias.c's control. */
static int s_lod_bias = -1;   /* rsx_draw_engine_lod_bias_on; set by rsx_draw_engine_init */
static void eng_lod_bias_read(void)
{
    const char* e = getenv("RSX_ENGINE_LOD_BIAS");
    s_lod_bias = !(e && *e == '0');
}
int rsx_draw_engine_lod_bias_on(void)
{
    if (s_lod_bias < 0) eng_lod_bias_read();
    return s_lod_bias;
}
/* SET_TEXTURE_BORDER_COLOR as rsx_be_sampler_desc.border. The colour is
 * ARGB; a depth texture compares against its low 24 bits as depth. inFAMOUS
 * 2's sun shadow maps (DEPTH24_D8, wrap BORDER, a depth compare) set
 * 0x00FFFFFF, depth 1.0, so a lookup outside the map compares against the far
 * plane; read as transparent black it compared against 0 instead and flipped
 * the shadow term for everything the map does not cover.
 * PS3RECOMP_ENG_BORDER=0: always transparent black, the old behaviour. */
static u8 eng_border_class(u32 format, u32 border)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_BORDER"); on = e ? atoi(e) : 1; }
    if (!on) return 0u;
    const u32 base = format & 0x9Fu;               /* without the LN/UN bits */
    if (base >= 0x90u && base <= 0x93u)            /* DEPTH24_D8(_FLOAT), DEPTH16(_FLOAT) */
        return (border & 0x00FFFFFFu) == 0x00FFFFFFu ? 2u : 0u;   /* 1.0 -> white, 0 -> black */
    if (border == 0x00000000u) return 0u;
    if (border == 0xFF000000u) return 1u;
    if (border == 0xFFFFFFFFu) return 2u;
    return 3u;                                     /* not expressible: edge clamp */
}

static void eng_decode_sampler(u32 filter, u32 wrap, u32 control0,
                               rsx_be_sampler_desc* out)
{
    const u32 minf = (filter >> 16) & 7u;
    const u32 magf = (filter >> 24) & 7u;
    out->min_linear  = (u8)(minf == 2 || minf == 4 || minf == 6);
    out->mag_linear  = (u8)(magf == 2);
    out->mip_present = (u8)(minf >= 3);
    out->mip_linear  = (u8)(minf == 5 || minf == 6);
    out->wrap_s = (u8)(wrap & 0xFu);
    out->wrap_t = (u8)((wrap >> 8) & 0xFu);
    out->wrap_r = (u8)((wrap >> 16) & 0xFu);
    out->min_lod = (float)((control0 >> 19) & 0xFFFu) / 256.0f;
    out->max_lod = out->mip_present ? (float)((control0 >> 7) & 0xFFFu) / 256.0f
                                    : 0.0f;
    if (out->max_lod < out->min_lod) out->max_lod = out->min_lod;
#ifdef RSX_LOD_BIAS_CONTROL
    out->lod_bias = 0.0f;
#else
    out->lod_bias = rsx_draw_engine_lod_bias_on() ? rsx_be_lod_bias(filter) : 0.0f;
#endif
}

/* ---- pipelines ----------------------------------------------------------- */

/* Vertex units enabled with a size: control0 bit 31, the image rect's halves
 * (rsx_dsp_get_vertex_texture's fields), read without decoding the rest. */
static u32 eng_vtex_mask(void)
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        const u32 base = 0x0900u + u * 0x20u;
        const u32 rect = rsx_dsp_reg(&g.rsx, base + 0x18u);
        if ((rsx_dsp_reg(&g.rsx, base + 0x0Cu) >> 31) && (rect >> 16) && (rect & 0xFFFFu))
            mask |= 1u << u;
    }
    return mask;
}

/* Units addressed in texels (RSX_TEX_FMT_UNNORM), with each one's size in
 * dim. No host sampling mode is unnormalised for these, so the fragment
 * program divides the coordinates instead, and the divisor makes the sizes
 * pipeline identity (rsx_live_draw.c keys them the same way). */
/* The texture units' registers, each decoded the first time a draw reads it
 * (inside sink_end) and kept for the rest of that draw; methods cannot
 * change them mid-draw. A pipeline memo hit reads only the units it binds.
 * Control: ENG_DTX_STALE keeps the decodes from one draw to the next. */
static rsx_dsp_texture s_dtx[RSX_DSP_NUM_TEXTURES];
static int s_dtx_ok;
static u32 s_dtx_have;   /* units decoded in this draw */
static void eng_get_tex(u32 u, rsx_dsp_texture* t)
{
    if (s_dtx_ok && u < RSX_DSP_NUM_TEXTURES) {
        if (!((s_dtx_have >> u) & 1u)) {
            rsx_dsp_get_texture(&g.rsx, u, &s_dtx[u]);
            s_dtx_have |= 1u << u;
        }
        *t = s_dtx[u];
    } else rsx_dsp_get_texture(&g.rsx, u, t);
}
static u32 eng_unnorm_units(u32 dim[RSX_DSP_NUM_TEXTURES][3])
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        rsx_dsp_texture t;
        eng_get_tex(u, &t);
        dim[u][0] = dim[u][1] = dim[u][2] = 0;
        if (!t.enabled || !(t.format & RSX_TEX_FMT_UNNORM) || !t.width || !t.height)
            continue;
        mask |= 1u << u;
        dim[u][0] = t.width;
        dim[u][1] = t.height;
        dim[u][2] = t.depth;
    }
    return mask;
}

/* Units bound to a 3D texture (SET_TEXTURE_FORMAT dimension 3 with a
 * depth), declared Texture3D and sampled with three coordinates. Only when
 * the backend can create one: otherwise the first slice stays a 2D texture
 * and the program samples it in 2D, as before. */
static u32 eng_volume_mask(void)
{
    if (!g.be->texture_create_3d || !g.be->texture_upload_3d) return 0;
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        rsx_dsp_texture t;
        eng_get_tex(u, &t);
        if (t.enabled && !t.cubemap && t.dimension == 3 && t.depth > 1 && t.width && t.height)
            mask |= 1u << u;
    }
    return mask;
}

static u32 eng_cube_mask(void)
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        rsx_dsp_texture t;
        eng_get_tex(u, &t);
        /* A cube face is square by construction, so a non-square image
         * cannot be one; the fragment program is compiled against this mask
         * and a texturecube slot filled with a 2D texture is a validation
         * failure, not a wrong pixel. */
        if (t.enabled && t.cubemap && t.width && t.width == t.height)
            mask |= 1u << u;
    }
    return mask;
}

/* Are both of the guest's own programs resident? One answer, used by the
 * layout and by the pipeline, because they must not disagree: the built-in
 * program declares all sixteen inputs, so narrowing the layout for it would
 * leave the pipeline's vertex descriptor short of what the shader reads. */
/* The draw's programs, looked up once per draw (sink_end) and reused by its
 * later stages: registers and program memory cannot change mid-draw. */
static struct {
    int ok, ret;
    const u8* vp_uc; const u8* fp_uc;
    u32 vp_instrs, fp_size;
    const eng_vp_memo* vpi; const eng_fp_memo* fpi;
} s_dprog;
static int s_dprog_on;   /* inside sink_end */

static int eng_guest_programs_ex(const u8** out_vp, u32* out_vp_instrs,
                                 const u8** out_fp, u32* out_fp_size,
                                 const eng_vp_memo** out_vpi, const eng_fp_memo** out_fpi)
{
    if (s_dprog_on && s_dprog.ok) {
        if (out_vp) *out_vp = s_dprog.vp_uc;
        if (out_vp_instrs) *out_vp_instrs = s_dprog.vp_instrs;
        if (out_fp) *out_fp = s_dprog.fp_uc;
        if (out_fp_size) *out_fp_size = s_dprog.fp_size;
        if (out_vpi) *out_vpi = s_dprog.vpi;
        if (out_fpi) *out_fpi = s_dprog.fpi;
        return s_dprog.ret;
    }
    const u8* vp_uc = NULL;
    u32 vp_instrs = 0;
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    const eng_vp_memo* vpi = eng_vp_info(start);
    if (vpi) {
        vp_uc = (const u8*)(g.rsx.vp + start * 4);
        vp_instrs = vpi->instrs;
    }

    /* A zero SET_SHADER_PROGRAM is "none", not "the program at offset 0": the
     * register carries the location in its low two bits, so a real program can
     * never read back as zero. */
    const u8* fp_uc = NULL;
    u32 fp_size = 0;
    const eng_fp_memo* fpi = NULL;
    if (rsx_dsp_reg(&g.rsx, 0x08E4)) {
        u32 fp_loc = 0;
        const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
        fpi = eng_fp_info(fp_loc, fp_off);
        if (fpi) { fp_uc = fpi->uc; fp_size = fpi->size; }
    }

    if (out_vp) *out_vp = vp_uc;
    if (out_vp_instrs) *out_vp_instrs = vp_instrs;
    if (out_fp) *out_fp = fp_uc;
    if (out_fp_size) *out_fp_size = fp_size;
    if (out_vpi) *out_vpi = vpi;
    if (out_fpi) *out_fpi = fpi;
    if (s_dprog_on) {
        s_dprog.ok = 1; s_dprog.ret = vp_instrs && fp_size;
        s_dprog.vp_uc = vp_uc; s_dprog.vp_instrs = vp_instrs;
        s_dprog.fp_uc = fp_uc; s_dprog.fp_size = fp_size;
        s_dprog.vpi = vpi; s_dprog.fpi = fpi;
    }
    return vp_instrs && fp_size;
}

static int eng_guest_programs(const u8** out_vp, u32* out_vp_instrs,
                              const u8** out_fp, u32* out_fp_size)
{
    return eng_guest_programs_ex(out_vp, out_vp_instrs, out_fp, out_fp_size, NULL, NULL);
}

/* The layout the active vertex program actually reads. An uncertain analysis
 * falls back to all sixteen registers (rsx_live_draw.c:3625-3643). */
static void eng_vertex_layout(rsx_vertex_layout_plan* layout)
{
    u32 mask = 0xFFFFu;
    const eng_vp_memo* vpi = NULL;
    if (eng_guest_programs_ex(NULL, NULL, NULL, NULL, &vpi, NULL) && vpi)
        mask = vpi->input_mask;
    rsx_vertex_layout_plan_init(layout, mask);
}

/* What a draw runs before a title has loaded programs of its own.
 *
 * The reference engine has no fallback and drops such a draw, because a title
 * always has both programs resident by the time it draws anything. A general
 * toolkit does not get to assume that: the host harness's fixed-function modes
 * are exactly this case, and so is the first frame of a title that clears and
 * flips before its first SET_TRANSFORM_PROGRAM. It is written in the same HLSL
 * shape the decompilers emit -- ATTRn inputs, the COLOR0/TEXCOORD varyings, the
 * VPConst block and the viewport epilogue -- so it goes through the one
 * pipeline_create the backend already implements rather than needing a second
 * entry point for a built-in shader.
 *
 * Vertex constant rows 0..3 are the transform when the guest programmed them
 * and identity when it did not: an all-zero matrix would collapse every vertex
 * onto the origin. */
static const char* const kEngFixedVS =
"struct VSInput {\n"
"    float4 a0:ATTR0;  float4 a1:ATTR1;  float4 a2:ATTR2;  float4 a3:ATTR3;\n"
"    float4 a4:ATTR4;  float4 a5:ATTR5;  float4 a6:ATTR6;  float4 a7:ATTR7;\n"
"    float4 a8:ATTR8;  float4 a9:ATTR9;  float4 a10:ATTR10; float4 a11:ATTR11;\n"
"    float4 a12:ATTR12; float4 a13:ATTR13; float4 a14:ATTR14; float4 a15:ATTR15;\n"
"};\n"
"struct VSOutput {\n"
"    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1;\n"
"    float4 fog:FOG;\n"
"    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
"    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
"    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
"};\n"
"cbuffer VPConst : register(b0) {\n"
"    float4 vp_c[512];\n"
"    float4 vp_posscale;\n"
"    float4 vp_posoffset;\n"
"};\n"
"VSOutput main(VSInput input) {\n"
"    float4 _p = float4(dot(vp_c[0], input.a0), dot(vp_c[1], input.a0),\n"
"                       dot(vp_c[2], input.a0), dot(vp_c[3], input.a0));\n"
"    float _m = dot(abs(vp_c[0]), 1.0) + dot(abs(vp_c[1]), 1.0)\n"
"             + dot(abs(vp_c[2]), 1.0) + dot(abs(vp_c[3]), 1.0);\n"
"    if (_m == 0.0) _p = input.a0;\n"
"    VSOutput Out;\n"
"    Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);\n"
"    Out.col0 = input.a3; Out.col1 = float4(0,0,0,1); Out.fog = (float4)0;\n"
"    Out.t0 = input.a8; Out.t1 = (float4)0; Out.t2 = (float4)0; Out.t3 = (float4)0;\n"
"    Out.t4 = (float4)0; Out.t5 = (float4)0; Out.t6 = (float4)0; Out.t7 = (float4)0;\n"
"    Out.t8 = (float4)0; Out.t9 = (float4)0;\n"
"    return Out;\n"
"}\n";

static const char* const kEngFixedPS =
"struct PSInput {\n"
"    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
"    float4 fog : FOG;\n"
"    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
"    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n"
"};\n"
"float4 main(PSInput input) : SV_TARGET { return input.col0; }\n";

/* The texture units a translated pixel program samples. Every sampling call
 * the decompiler emits names its unit's sampler, rsx_samp[N], whatever the
 * texture's own spelling (rsx_tex[N] or, with a cube unit, rsx_texN); the
 * declaration's rsx_samp[16] is out of range and so not counted. */
static u32 eng_sampled_units(const char* ps)
{
    u32 mask = 0;
    for (const char* q = ps; (q = strstr(q, "rsx_samp[")) != NULL; q += 9) {
        const unsigned long u = strtoul(q + 9, NULL, 10);
        if (u < RSX_BE_MAX_TEXTURES) mask |= 1u << u;
    }
    return mask;
}

/* The pipeline for this draw, built once per distinct key. A negative result
 * is cached too (handle 0), so a program pair that will not translate is not
 * retried on every draw of every frame. `out_tex_used` gets the units the
 * pixel program samples: all of them for the built-in pair, which keeps
 * every enabled unit bound as before; its high 16 bits, the units to bind
 * through rsx_draw_backend.srgb_view. */
/* Up to 16 comma-separated hex hashes from an environment variable. */
static u32 eng_parse_hash_list(const char* name, u64 out[16])
{
    const char* e = getenv(name);
    u32 n = 0;
    while (e && *e && n < 16) {
        char* end;
        const u64 v = strtoull(e, &end, 16);
        if (end == e) break;
        if (v) out[n++] = v;
        if (*end != ',') break;
        e = end + 1;
    }
    return n;
}

/* The per-draw fragment-program debug knobs; nonzero drops the draw.
 *
 * RSX_ENGINE_SKIP_FP=<hex>[,<hex>...] drops every draw through those
 * fragment programs: which pass paints a wrong smear, halo or black band is
 * found by removing passes one at a time.
 *
 * RSX_ENGINE_REGDUMP_FP=<hex>[,<hex>...] prints the non-zero words of the
 * whole RSX register file at the first draw through each of those programs,
 * so the state of a broken pass can be diffed register by register against a
 * working one -- which state it sets that the engine does not honour. */
static int eng_debug_fp(u64 fp_hash, u32 pipeline)
{
    static int init;
    static u64 skip[16], dump[16];
    static u32 n_skip, n_dump, dumped;
    if (!init) {
        init = 1;
        n_skip = eng_parse_hash_list("RSX_ENGINE_SKIP_FP", skip);
        n_dump = eng_parse_hash_list("RSX_ENGINE_REGDUMP_FP", dump);
    }
    for (u32 i = 0; i < n_dump; i++) {
        if (dump[i] != fp_hash || (dumped & (1u << i))) continue;
        dumped |= 1u << i;
        fprintf(stderr, "[rsx regdump] fp %016llx pipe %u frame %u begin\n",
                (unsigned long long)fp_hash, pipeline, g.frames);
        for (u32 r = 0; r < RSX_DSP_NUM_REGS; r++)
            if (g.rsx.regs[r])
                fprintf(stderr, "[rsx regdump] 0x%04X = 0x%08X\n", r * 4u, g.rsx.regs[r]);
        fprintf(stderr, "[rsx regdump] fp %016llx end\n", (unsigned long long)fp_hash);
    }
    for (u32 i = 0; i < n_skip; i++)
        if (skip[i] == fp_hash) return 1;
    return 0;
}

/* RSX_ENGINE_VTXDUMP_FP=<hex>[,<hex>...] prints, at the first draw through
 * each of those programs, the non-zero transform constants and a sample of
 * the fetched vertices exactly as the host vertex shader receives them (one
 * float4 per used attribute), to diff a draw's inputs against an RPCS3
 * capture of the same draw. RSX_ENGINE_VTXDUMP_MINREFS=<n> prints the
 * constants alone of every draw of at least n vertex references, each line
 * tagged with the frame, to find the frame that matches a capture. */
static void eng_debug_vertices(u64 fp_hash, const rsx_vertex_layout_plan* layout)
{
    static int init;
    static u64 dump[16];
    static u32 n_dump, dumped, min_refs;
    if (!init) {
        init = 1;
        n_dump = eng_parse_hash_list("RSX_ENGINE_VTXDUMP_FP", dump);
        const char* m = getenv("RSX_ENGINE_VTXDUMP_MINREFS");
        min_refs = m ? (u32)strtoul(m, NULL, 0) : 0u;
    }
    if (min_refs && dc.n_source_refs >= min_refs) {
        fprintf(stderr, "[rsx vtxconst] frame %u fp %016llx refs %u\n", g.frames,
                (unsigned long long)fp_hash, dc.n_source_refs);
        for (u32 c = 0; c < RSX_DSP_NUM_CONSTANTS; c++) {
            const u32* w = g.rsx.constants[c];
            if (!(w[0] | w[1] | w[2] | w[3])) continue;
            float f[4];
            memcpy(f, w, sizeof f);
            fprintf(stderr, "[rsx vtxconst] %u c[%u] = %g %g %g %g\n", g.frames, c,
                    f[0], f[1], f[2], f[3]);
        }
    }
    for (u32 i = 0; i < n_dump; i++) {
        if (dump[i] != fp_hash || (dumped & (1u << i))) continue;
        dumped |= 1u << i;
        fprintf(stderr, "[rsx vtxdump] fp %016llx frame %u prim %u refs %u verts %u attrs 0x%04X"
                        " divider 0x%08X\n", (unsigned long long)fp_hash, g.frames,
                g.rsx.current_primitive, dc.n_source_refs, dc.n_verts, layout->mask,
                rsx_dsp_reg(&g.rsx, 0x1FC0));
        for (u32 c = 0; c < RSX_DSP_NUM_CONSTANTS; c++) {
            const u32* w = g.rsx.constants[c];
            if (!(w[0] | w[1] | w[2] | w[3])) continue;
            float f[4];
            memcpy(f, w, sizeof f);
            fprintf(stderr, "[rsx vtxdump] c[%u] = %g %g %g %g\n", c, f[0], f[1], f[2], f[3]);
        }
        for (u32 v = 0; v < dc.n_verts; v = v < 8u ? v + 1u : v + 16000u) {
            const float* f = (const float*)(dc.verts + (size_t)v * layout->stride);
            fprintf(stderr, "[rsx vtxdump] v%u id %u:", v, dc.refs[v].vertex_id);
            for (u32 a = 0; a < layout->count; a++)
                fprintf(stderr, " a%u(%g %g %g %g)", layout->attrs[a],
                        f[a * 4], f[a * 4 + 1], f[a * 4 + 2], f[a * 4 + 3]);
            fprintf(stderr, "\n");
        }
    }
}

/* User clip planes. NV4097_SET_USER_CLIP_PLANE_CONTROL (0x1478) holds one
 * 4-bit op per plane (bits 0..23, planes 0..5): 0 disabled, 1 ENABLE_LT, 2
 * ENABLE_GE. The vertex program writes the six distances into o[5].yzw and
 * o[6].yzw (o[5].x is fog, o[6].x the point size). As RPCS3 does
 * (fill_user_clip_data + the VP reg_table): GE keeps d >= 0 (factor +1), LT
 * keeps d <= 0 (factor -1), a disabled plane never clips. A planar
 * reflection clips its mirrored scene at the mirror plane this way; ignored,
 * everything behind the plane was drawn into the reflection.
 * Returns the op per plane, two bits each (0 = no plane enabled), the form
 * rsx_vp_apply_user_clip takes. PS3RECOMP_ENG_USER_CLIP=0 ignores the
 * register (the old behaviour). */
static u32 eng_user_clip_key(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_USER_CLIP"); on = e ? atoi(e) : 1; }
    if (!on) return 0;
    const u32 ctl = rsx_dsp_reg(&g.rsx, 0x1478u);
    u32 key = 0;
    for (u32 p = 0; p < 6; p++) {
        const u32 op = (ctl >> (p * 4u)) & 0xFu;
        if (op == 1u || op == 2u) key |= op << (p * 2u);
    }
    return key;
}

/* A guest fragment program's name for the debug knobs: its structural hash
 * (inline constants excluded) seeded with the FNV offset basis, the value
 * RSX_FP_DEBUG matches in the decompiler. Unlike a backend pipeline handle it
 * does not depend on the order programs are first drawn in, so a program
 * found in one run is named the same in the next. 0 for the built-in one. */
static u64 eng_fp_debug_hash(const u8* fp_uc, u32 fp_size)
{
    return fp_uc && fp_size
        ? rsx_fp_structural_hash(fp_uc, fp_size, 1469598103934665603ull) : 0;
}

/* ---- vertex constants by changed blocks ----------------------------------- */

/* RSX_ENGINE_VS_DIRTY=1 (read at init): after an upload, a backend with
 * update_vs_constants that holds the last file gets the 16-constant blocks
 * the dispatcher marked changed since then (rsx_dispatch.const_dirty), copied
 * into vp_cb, instead of the whole 8 KB copied twice. =2 also compares vp_cb
 * with the constants after each such copy and counts the files that differ
 * (rsx_draw_engine_vs_dirty_stats; logged). Off: whole files, as before. */
static struct { int mode; u32 ranged, whole, wrong; } s_vsd;

void rsx_draw_engine_vs_dirty_stats(u32 out[3])
{
    out[0] = s_vsd.ranged; out[1] = s_vsd.whole; out[2] = s_vsd.wrong;
}

static void eng_vs_dirty_check(void)
{
    if (memcmp(g.vp_cb, g.rsx.constants, RSX_DSP_NUM_CONSTANTS * 16u)) {
        s_vsd.wrong++;
        static u32 said;
        if (PS3_LOG_FIRST(said, 16))
            fprintf(stderr, "[rsx engine] vs constants by blocks: the file differs from a whole copy"
                            " (frame %u, blocks 0x%08X)\n", g.frames, g.rsx.const_dirty);
    }
    if (!((s_vsd.ranged + 1u) & 0x3FFFFu))
        fprintf(stderr, "[rsx engine] vs constants by blocks: %u by blocks, %u whole, %u differ\n",
                s_vsd.ranged + 1u, s_vsd.whole, s_vsd.wrong);
}

/* ---- change-tracking statistics ------------------------------------------ */

/* RSX_ENGINE_CT_STATS=<frames>: every <frames> presented frames, per frame: the draws
 * that reached the constant bind; rebinds of the constant file by cause (an upload
 * moved const_gen, the viewport tail differs, both, nothing bound); the words and
 * 16-constant blocks a rebind changed (against the copy last bound); and how far each
 * pipeline-memo key is from the previous draw's: equal, or how many of its groups
 * differ (programs, vertex layout, surface set, user clip, vertex textures, render
 * state, each texture unit), and which groups. A diagnostic: what change tracking
 * can save. */
#define ENG_CT_GROUPS (6 + RSX_DSP_NUM_TEXTURES)
static struct {
    int every;                          /* -1 unread */
    int timing;                         /* <frames>t: the TSC times alone */
    u32 frames;
    unsigned long long draws, rb_gen, rb_tail, rb_both, rb_unbound, rb_nochange, words, blocks;
    unsigned long long blk_hist[6];     /* blocks a gen rebind changed: 0, 1, 2, 3-4, 5-8, 9+ */
    unsigned long long pm, pm_same, pm_raw_same, pm_hist[6], pm_grp[ENG_CT_GROUPS];
    unsigned long long cyc_copy, cyc_bind, n_copy, cyc_key, n_key, cyc_upd, n_same;   /* TSC ticks */
    u32 gw[ENG_CT_GROUPS][40];          /* the previous key's groups */
    u32 raw[512];                       /* the previous key's raw registers */
    int have;
} s_ct = { -1 };

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
static u64 eng_ct_ticks(void) { return __rdtsc(); }
#else
static u64 eng_ct_ticks(void) { return 0; }
#endif

static int eng_ct_on(void)
{
    if (s_ct.every < 0) {
        const char* e = getenv("RSX_ENGINE_CT_STATS");
        s_ct.every = e ? atoi(e) : 0;
        s_ct.timing = e && strchr(e, 't') != NULL;
        if (s_ct.every < 0) s_ct.every = 0;
    }
    return s_ct.every > 0;
}

/* The constant file is about to be compared with what was bound (`xf` the new tail). */
static void eng_ct_const(const float* xf)
{
    s_ct.draws++;
    const int gen = g.vp_cb_gen != g.rsx.const_gen;
    const int tail = !!memcmp(g.vp_cb + RSX_DSP_NUM_CONSTANTS * 16u, xf, 32u);
    if (!g.vp_cb_bound) { s_ct.rb_unbound++; return; }
    if (!gen && !tail) return;
    if (gen && tail) s_ct.rb_both++; else if (gen) s_ct.rb_gen++; else s_ct.rb_tail++;
    if (!gen) return;
    const u32* a = (const u32*)g.vp_cb;
    const u32* b = &g.rsx.constants[0][0];
    u32 words = 0, mask = 0;
    for (u32 i = 0; i < RSX_DSP_NUM_CONSTANTS * 4u; i++)
        if (a[i] != b[i]) { words++; mask |= 1u << (i / 64u); }
    const u32 nb = (u32)__builtin_popcount(mask);
    if (!words) s_ct.rb_nochange++;
    s_ct.words += words; s_ct.blocks += nb;
    s_ct.blk_hist[nb == 0 ? 0 : nb == 1 ? 1 : nb == 2 ? 2 : nb <= 4 ? 3 : nb <= 8 ? 4 : 5]++;
}

static void eng_ct_key(const rsx_vertex_layout_plan* layout, const rsx_be_render_state* rs,
                       rsx_be_format rt_fmt, u32 rt_count, int fixed,
                       const eng_vp_memo* vpi, const eng_fp_memo* fpi)
{
    u32 gw[ENG_CT_GROUPS][40];
    memset(gw, 0, sizeof gw);
    const int bb = !fixed && vpi->branch_bits_used;
    const u64 vh = fixed ? 0 : vpi->hash, fh = fixed ? 0 : fpi->hash;
    const u32 sampled = fixed ? 0 : fpi->sampled;
    u32* p = gw[0];
    p[0] = (u32)fixed | (u32)bb << 1; p[1] = rsx_dsp_shader_control(&g.rsx);
    p[2] = bb ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0;
    p[3] = (u32)vh; p[4] = (u32)(vh >> 32); p[5] = (u32)fh; p[6] = (u32)(fh >> 32); p[7] = sampled;
    gw[1][0] = layout->mask; gw[1][1] = layout->stride;
    p = gw[2];
    p[0] = (u32)rt_fmt; p[1] = rt_count; p[2] = g.surf_gen;
    p[3] = rsx_dsp_reg(&g.rsx, 0x1FECu); p[4] = rsx_dsp_reg(&g.rsx, 0x0208u);
    gw[3][0] = rsx_dsp_reg(&g.rsx, 0x1478u);
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        gw[4][u * 2] = rsx_dsp_reg(&g.rsx, 0x0900u + u * 0x20u + 0x0Cu);
        gw[4][u * 2 + 1] = rsx_dsp_reg(&g.rsx, 0x0900u + u * 0x20u + 0x18u);
    }
    { u32 n = 0;
#define X(name) gw[5][n++] = rs->name;
      ENG_RS_KEY_FIELDS(X)
#undef X
    }
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        const u32 base = 0x1A00u + u * 0x20u;
        if (!(rsx_dsp_reg(&g.rsx, base + 0x0Cu) >> 31) && !((sampled >> u) & 1u)) continue;
        u32* q = gw[6 + u];
        q[0] = 1;
        for (u32 i = 0; i < 8u; i++) q[1 + i] = rsx_dsp_reg(&g.rsx, base + i * 4u);
        q[9] = rsx_dsp_reg(&g.rsx, 0x1840u + u * 4u);
    }
    /* The raw registers a register-range check would compare instead. */
    u32 raw[512], n = 0;
    for (u32 r = 0x0300u; r < 0x0390u; r += 4u) raw[n++] = rsx_dsp_reg(&g.rsx, r);
    for (u32 r = 0x0A60u; r < 0x0A80u; r += 4u) raw[n++] = rsx_dsp_reg(&g.rsx, r);
    for (u32 r = 0x1830u; r < 0x1840u; r += 4u) raw[n++] = rsx_dsp_reg(&g.rsx, r);
    for (u32 r = 0x1840u; r < 0x1880u; r += 4u) raw[n++] = rsx_dsp_reg(&g.rsx, r);
    for (u32 r = 0x1A00u; r < 0x1C00u; r += 4u) raw[n++] = rsx_dsp_reg(&g.rsx, r);
    for (u32 r = 0x0900u; r < 0x0980u; r += 4u) raw[n++] = rsx_dsp_reg(&g.rsx, r);
    raw[n++] = rsx_dsp_reg(&g.rsx, 0x0208u); raw[n++] = rsx_dsp_reg(&g.rsx, 0x1FECu);
    raw[n++] = rsx_dsp_reg(&g.rsx, 0x1478u); raw[n++] = rsx_dsp_reg(&g.rsx, 0x1FF8u);
    raw[n++] = rsx_dsp_shader_control(&g.rsx);
    raw[n++] = (u32)vh; raw[n++] = (u32)(vh >> 32); raw[n++] = (u32)fh; raw[n++] = (u32)(fh >> 32);
    raw[n++] = layout->mask; raw[n++] = layout->stride; raw[n++] = (u32)rt_fmt; raw[n++] = rt_count;
    raw[n++] = g.surf_gen; raw[n++] = (u32)fixed;
    s_ct.pm++;
    if (s_ct.have) {
        u32 diff = 0;
        for (u32 k = 0; k < ENG_CT_GROUPS; k++)
            if (memcmp(gw[k], s_ct.gw[k], sizeof gw[k])) { diff++; s_ct.pm_grp[k]++; }
        if (!diff) s_ct.pm_same++;
        s_ct.pm_hist[diff == 0 ? 0 : diff == 1 ? 1 : diff == 2 ? 2 : diff == 3 ? 3 : diff <= 5 ? 4 : 5]++;
        if (!memcmp(raw, s_ct.raw, n * 4u)) s_ct.pm_raw_same++;
    }
    memcpy(s_ct.gw, gw, sizeof gw);
    memcpy(s_ct.raw, raw, n * 4u);
    s_ct.have = 1;
}

static void eng_ct_frame(void)
{
    if (++s_ct.frames < (u32)s_ct.every) return;
    const double f = (double)s_ct.frames;
    const double rb = (double)(s_ct.rb_gen + s_ct.rb_both);
    fprintf(stderr, "[ct-stats] %u frames, per frame: draws %.1f, rebinds gen %.1f tail %.1f both %.2f"
                    " unbound %.2f; per gen rebind: words %.1f blocks %.2f, unchanged %.1f%%,"
                    " blocks 0/1/2/3-4/5-8/9+ %.1f/%.1f/%.1f/%.1f/%.1f/%.1f%%\n",
            s_ct.frames, s_ct.draws / f, s_ct.rb_gen / f, s_ct.rb_tail / f, s_ct.rb_both / f,
            s_ct.rb_unbound / f, rb ? s_ct.words / rb : 0.0, rb ? s_ct.blocks / rb : 0.0,
            rb ? 100.0 * s_ct.rb_nochange / rb : 0.0,
            rb ? 100.0 * s_ct.blk_hist[0] / rb : 0.0, rb ? 100.0 * s_ct.blk_hist[1] / rb : 0.0,
            rb ? 100.0 * s_ct.blk_hist[2] / rb : 0.0, rb ? 100.0 * s_ct.blk_hist[3] / rb : 0.0,
            rb ? 100.0 * s_ct.blk_hist[4] / rb : 0.0, rb ? 100.0 * s_ct.blk_hist[5] / rb : 0.0);
    const double k = s_ct.pm ? (double)s_ct.pm : 1.0;
    fprintf(stderr, "[ct-stats] memo keys %.1f per frame: same as the previous %.1f%%, raw registers"
                    " same %.1f%%; groups differing 0/1/2/3/4-5/6+ %.1f/%.1f/%.1f/%.1f/%.1f/%.1f%%;"
                    " by group %% prog %.1f layout %.1f surf %.1f clip %.1f vtex %.1f rs %.1f units",
            s_ct.pm / f, 100.0 * s_ct.pm_same / k, 100.0 * s_ct.pm_raw_same / k,
            100.0 * s_ct.pm_hist[0] / k, 100.0 * s_ct.pm_hist[1] / k, 100.0 * s_ct.pm_hist[2] / k,
            100.0 * s_ct.pm_hist[3] / k, 100.0 * s_ct.pm_hist[4] / k, 100.0 * s_ct.pm_hist[5] / k,
            100.0 * s_ct.pm_grp[0] / k, 100.0 * s_ct.pm_grp[1] / k, 100.0 * s_ct.pm_grp[2] / k,
            100.0 * s_ct.pm_grp[3] / k, 100.0 * s_ct.pm_grp[4] / k, 100.0 * s_ct.pm_grp[5] / k);
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) fprintf(stderr, " %.1f", 100.0 * s_ct.pm_grp[6 + u] / k);
    fprintf(stderr, "\n");
    { static u64 t_us, t_tsc;
      const u64 now = eng_now_us(), tsc = eng_ct_ticks();
      if (t_us && now > t_us) fprintf(stderr, "[ct-stats] TSC %.1f ticks/us\n", (double)(tsc - t_tsc) / (double)(now - t_us));
      t_us = now; t_tsc = tsc; }
    fprintf(stderr, "[ct-stats] TSC ticks: constant copy %.0f + bind %.0f per rebind (%.0fk per frame),"
                    " memo key build and lookup %.0f per draw (%.0fk per frame)\n",
            s_ct.n_copy ? (double)s_ct.cyc_copy / s_ct.n_copy : 0.0,
            s_ct.n_copy ? (double)s_ct.cyc_bind / s_ct.n_copy : 0.0,
            (double)(s_ct.cyc_copy + s_ct.cyc_bind) / f / 1000.0,
            s_ct.n_key ? (double)s_ct.cyc_key / s_ct.n_key : 0.0, (double)s_ct.cyc_key / f / 1000.0);
    if (s_ct.cyc_upd)
        fprintf(stderr, "[ct-stats] TSC ticks: of which the key (built, or kept by groups) %.0f per draw;"
                        " previous draw's answer taken %.1f%%\n", s_ct.n_key ? (double)s_ct.cyc_upd / s_ct.n_key : 0.0,
                s_ct.n_key ? 100.0 * s_ct.n_same / s_ct.n_key : 0.0);
    const int every = s_ct.every, have = s_ct.have, timing = s_ct.timing;
    u32 gw[ENG_CT_GROUPS][40], raw[512];
    memcpy(gw, s_ct.gw, sizeof gw); memcpy(raw, s_ct.raw, sizeof raw);
    memset(&s_ct, 0, sizeof s_ct);
    s_ct.every = every; s_ct.have = have; s_ct.timing = timing;
    memcpy(s_ct.gw, gw, sizeof gw); memcpy(s_ct.raw, raw, sizeof raw);
}

/* ---- pipeline memo ------------------------------------------------------- */

/* RSX_ENGINE_PIPE_MEMO=1: eng_pipeline_get's answer, remembered against what
 * its key is derived from (eng_pm_key), so a draw whose inputs were seen
 * before skips the derivation: sixteen unit decodes, the surface scans and
 * the hashing. =2 derives as well and counts answers that differ
 * (rsx_draw_engine_pipe_memo_stats; logged). The pipeline table only grows,
 * so an index stays good; ENG_PM_DROP_TEX / _RS / _SURF leave an input out
 * (test_engine_pipeline_memo.c's controls). */
#define ENG_PM_SLOTS 4096u   /* in pairs: a key lives in either entry of its pair */
#define ENG_PM_WORDS 224u
typedef struct { u64 hash; u16 n, pipe; u32 used; u32 w[ENG_PM_WORDS]; } eng_pm_entry;
static eng_pm_entry s_pm[ENG_PM_SLOTS];
static struct { int mode; u32 hits, misses, wrong, clock; } s_pmst = { -1, 0, 0, 0, 0 };

static int eng_pm_mode(void)
{
    if (s_pmst.mode < 0) {
        const char* e = getenv("RSX_ENGINE_PIPE_MEMO");
        s_pmst.mode = e && (*e == '1' || *e == '2') ? *e - '0' : 0;
    }
    return s_pmst.mode;
}

void rsx_draw_engine_pipe_memo_stats(u32 out[3])
{
    out[0] = s_pmst.hits; out[1] = s_pmst.misses; out[2] = s_pmst.wrong;
}

/* Everything the key and the two return values before it depend on, raw. A
 * unit counts when it is enabled or the program samples it (the shadow and
 * antialiased-source rules read sampled units whatever their enable bit).
 * More than the key needs in places (a whole register where a field would
 * do): that costs hits, never correctness. */
static u32 eng_pm_key(u32* w, const rsx_vertex_layout_plan* layout,
                      const rsx_be_render_state* rs, rsx_be_format rt_fmt, u32 rt_count,
                      int fixed, const eng_vp_memo* vpi, const eng_fp_memo* fpi, u64* out_hash)
{
    u32 n = 0;
    const int bb = !fixed && vpi->branch_bits_used;
    const u64 vh = fixed ? 0 : vpi->hash, fh = fixed ? 0 : fpi->hash;
    w[n++] = (u32)fixed | (u32)bb << 1;
    w[n++] = layout->mask;
    w[n++] = layout->stride;
    w[n++] = (u32)rt_fmt;
    w[n++] = rt_count;
#ifdef ENG_PM_DROP_SURF
    w[n++] = 0;
#else
    w[n++] = g.surf_gen;
#endif
    w[n++] = rsx_dsp_reg(&g.rsx, 0x1FECu);           /* sRGB write enable */
    w[n++] = rsx_dsp_reg(&g.rsx, 0x0208u);           /* surface format: colour, antialias */
    w[n++] = rsx_dsp_shader_control(&g.rsx);
    w[n++] = bb ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0;
    w[n++] = rsx_dsp_reg(&g.rsx, 0x1478u);           /* user clip planes */
    w[n++] = (u32)vh; w[n++] = (u32)(vh >> 32);
    w[n++] = (u32)fh; w[n++] = (u32)(fh >> 32);
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        w[n++] = rsx_dsp_reg(&g.rsx, 0x0900u + u * 0x20u + 0x0Cu);
        w[n++] = rsx_dsp_reg(&g.rsx, 0x0900u + u * 0x20u + 0x18u);
    }
#ifndef ENG_PM_DROP_RS
#define X(name) w[n++] = rs->name;
    ENG_RS_KEY_FIELDS(X)
#undef X
#else
    (void)rs;
#endif
    const u32 sampled = fixed ? 0 : fpi->sampled;
    u32* units = &w[n++];
    *units = 0;
#ifndef ENG_PM_DROP_TEX
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        const u32 base = 0x1A00u + u * 0x20u;
        if (!(rsx_dsp_reg(&g.rsx, base + 0x0Cu) >> 31) && !((sampled >> u) & 1u)) continue;
        *units |= 1u << u;
        for (u32 i = 0; i < 8u; i++) w[n++] = rsx_dsp_reg(&g.rsx, base + i * 4u);
        w[n++] = rsx_dsp_reg(&g.rsx, 0x1840u + u * 4u);
    }
#else
    (void)sampled;
#endif
    u64 h = 0x9E3779B97F4A7C15ull ^ n;
    for (u32 i = 0; i < n; i++) { h = (h ^ w[i]) * 0xFF51AFD7ED558CCDull; h ^= h >> 32; }
    *out_hash = h;
    return n;
}

/* The derivation ended at pipelines[pipe - 1]: remember it, or in the check
 * mode compare it with what the memo said. */
static void eng_pm_note(eng_pm_entry* e, u64 h, const u32* w, u32 n, u32 hit, u32 pipe)
{
    if (!e) return;
    if (hit) {
        if (hit != pipe) {
            s_pmst.wrong++;
            static u32 said;
            if (PS3_LOG_FIRST(said, 16))
                fprintf(stderr, "[rsx engine] pipeline memo: %u remembered, %u derived\n", hit, pipe);
        }
        return;
    }
    e->hash = h; e->n = (u16)n; e->pipe = (u16)pipe; e->used = ++s_pmst.clock;
    memcpy(e->w, w, n * 4u);
}

/* RSX_ENGINE_PM_GROUPS=1 (read at init; with the memo): the key is kept from
 * one draw to the next in a fixed layout of groups, and a group's words are
 * rebuilt and its hash taken again only when its inputs differ from what the
 * key holds: the programs (7 words), the vertex layout (2), the surface set
 * (5), the user clip planes (1), the vertex textures (8), the render state
 * (32), the units counted (1, a bit per unit), then each texture unit (10: 1,
 * its 8 registers and its control word when it is enabled or sampled, else
 * 0). The inputs of eng_pm_key, so the same answers. The key's hash is the
 * XOR of its groups' hashes. A draw whose groups all match the previous
 * draw's takes that draw's answer without a lookup; any other hit is a match
 * of the whole key: every word but those of units not counted, which are 0 in
 * both keys when the counted units match. Its own table: the entries' heads
 * side by side (a pair in one cache line), their words apart. Mode 2 of the
 * memo also builds the key whole and counts keys that differ
 * (rsx_draw_engine_pm_groups_stale). Controls (test_engine_pipeline_memo.c):
 * ENG_PK_UNIT_STALE rebuilds a unit's group only when the unit is turned on
 * or off, ENG_PK_RS_STALE never rebuilds the render state's. */
enum { PK_G_PROG, PK_G_LAYOUT, PK_G_SURF, PK_G_CLIP, PK_G_VTEX, PK_G_RS, PK_G_UNIT0,
       PK_GROUPS = PK_G_UNIT0 + RSX_DSP_NUM_TEXTURES };
#define X(name) + 1
enum { PK_RS_WORDS = 0 ENG_RS_KEY_FIELDS(X) };
#undef X
#define PK_UNIT_WORDS 10u
#define PK_OFF_RS     23u
#define PK_OFF_UNITS  (PK_OFF_RS + PK_RS_WORDS)      /* the units counted */
#define PK_OFF_UNIT   (PK_OFF_UNITS + 1u)
#define PK_WORDS      (PK_OFF_UNIT + RSX_DSP_NUM_TEXTURES * PK_UNIT_WORDS)
static const u8 s_pk_off[PK_G_UNIT0] = { 0, 7, 9, 14, 15, PK_OFF_RS };
static const u8 s_pk_len[PK_G_UNIT0] = { 7, 2, 5, 1, 8, PK_RS_WORDS };
_Static_assert(PK_RS_WORDS == 32 && PK_OFF_UNITS == 55, "the group key's layout");
#define PK_SLOTS 4096u     /* in pairs, as s_pm */
typedef struct { u64 hash; u32 pipe, used; } eng_pk_head;
static eng_pk_head s_pkh[PK_SLOTS];
static u32 s_pkw[PK_SLOTS][PK_WORDS];

static int s_pk_mode;
static struct {
    u32 w[PK_WORDS];
    u64 sub[PK_GROUPS];         /* each group's hash */
    u64 h;                      /* their XOR */
    rsx_be_render_state rs;     /* what the render-state group was built from */
    int init;                   /* w, sub and h hold a key */
    u32 last;                   /* the answer to the key in w (pipelines[] + 1), 0 = none */
    u32 last_slot;              /* the entry that holds it */
    u32 slot;                   /* this lookup's entry: its hit, or the one a miss fills */
    u32 stale;                  /* mode 2: keys that differed from the whole build */
} s_pk;

u32 rsx_draw_engine_pm_groups_stale(void) { return s_pk.stale; }

static void eng_pk_reset(void)
{
    memset(&s_pk, 0, sizeof s_pk);
    memset(s_pkh, 0, sizeof s_pkh);
}

static u32 eng_pk_goff(u32 grp) { return grp < PK_G_UNIT0 ? s_pk_off[grp] : PK_OFF_UNIT + (grp - PK_G_UNIT0) * PK_UNIT_WORDS; }
static u32 eng_pk_glen(u32 grp) { return grp < PK_G_UNIT0 ? s_pk_len[grp] : PK_UNIT_WORDS; }

/* n words equal; a constant n compiles to vector compares. */
static inline int eng_pk_eq(const u32* a, const u32* b, u32 n)
{
    u32 d = 0;
    for (u32 i = 0; i < n; i++) d |= a[i] ^ b[i];
    return d == 0;
}

/* Two words a step: it picks the entry's pair, the compare decides. */
static u64 eng_pk_hash(u32 grp, const u32* w, u32 n)
{
    u64 h = 0x9E3779B97F4A7C15ull * (grp + 1u);
    u32 i = 0;
    for (; i + 2u <= n; i += 2u) {
        h = (h ^ ((u64)w[i] | (u64)w[i + 1u] << 32)) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    if (i < n) { h = (h ^ w[i]) * 0xFF51AFD7ED558CCDull; h ^= h >> 29; }
    return h;
}

/* The groups' words, as eng_pm_key reads them. */
static void eng_pk_prog(u32* o, int fixed, const eng_vp_memo* vpi, const eng_fp_memo* fpi)
{
    const int bb = !fixed && vpi->branch_bits_used;
    const u64 vh = fixed ? 0 : vpi->hash, fh = fixed ? 0 : fpi->hash;
    o[0] = (u32)fixed | (u32)bb << 1;
    o[1] = rsx_dsp_shader_control(&g.rsx);
    o[2] = bb ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0;
    o[3] = (u32)vh; o[4] = (u32)(vh >> 32);
    o[5] = (u32)fh; o[6] = (u32)(fh >> 32);
}
static void eng_pk_surf(u32* o, rsx_be_format rt_fmt, u32 rt_count)
{
    o[0] = (u32)rt_fmt;
    o[1] = rt_count;
#ifdef ENG_PM_DROP_SURF
    o[2] = 0;
#else
    o[2] = g.surf_gen;
#endif
    o[3] = rsx_dsp_reg(&g.rsx, 0x1FECu);              /* sRGB write enable */
    o[4] = rsx_dsp_reg(&g.rsx, 0x0208u);              /* surface format: colour, antialias */
}
static void eng_pk_vtex(u32* o)
{
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        o[u * 2u]      = rsx_dsp_reg(&g.rsx, 0x0900u + u * 0x20u + 0x0Cu);
        o[u * 2u + 1u] = rsx_dsp_reg(&g.rsx, 0x0900u + u * 0x20u + 0x18u);
    }
}
static void eng_pk_rs(u32* o, const rsx_be_render_state* rs)
{
    u32 n = 0;
#define X(name) o[n++] = rs->name;
    ENG_RS_KEY_FIELDS(X)
#undef X
}
static int eng_pk_unit_on(u32 u, u32 sampled)
{
    return (rsx_dsp_reg(&g.rsx, 0x1A0Cu + u * 0x20u) >> 31) || ((sampled >> u) & 1u);
}

/* The whole key, from nothing: the start, and mode 2's comparison. */
static void eng_pk_build(u32* w, const rsx_vertex_layout_plan* layout, const rsx_be_render_state* rs,
                         rsx_be_format rt_fmt, u32 rt_count, int fixed,
                         const eng_vp_memo* vpi, const eng_fp_memo* fpi)
{
    memset(w, 0, PK_WORDS * 4u);
    eng_pk_prog(w + s_pk_off[PK_G_PROG], fixed, vpi, fpi);
    w[s_pk_off[PK_G_LAYOUT]] = layout->mask;
    w[s_pk_off[PK_G_LAYOUT] + 1u] = layout->stride;
    eng_pk_surf(w + s_pk_off[PK_G_SURF], rt_fmt, rt_count);
    w[s_pk_off[PK_G_CLIP]] = rsx_dsp_reg(&g.rsx, 0x1478u);   /* user clip planes */
    eng_pk_vtex(w + s_pk_off[PK_G_VTEX]);
#ifndef ENG_PM_DROP_RS
    eng_pk_rs(w + PK_OFF_RS, rs);
#endif
#ifndef ENG_PM_DROP_TEX
    const u32 sampled = fixed ? 0 : fpi->sampled;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        if (!eng_pk_unit_on(u, sampled)) continue;
        u32* q = w + PK_OFF_UNIT + u * PK_UNIT_WORDS;
        w[PK_OFF_UNITS] |= 1u << u;
        q[0] = 1u;
        for (u32 i = 0; i < 8u; i++) q[1u + i] = rsx_dsp_reg(&g.rsx, 0x1A00u + u * 0x20u + i * 4u);
        q[9] = rsx_dsp_reg(&g.rsx, 0x1840u + u * 4u);
    }
#endif
}

static void eng_pk_rehash(u32 grp)
{
    const u64 s = eng_pk_hash(grp, s_pk.w + eng_pk_goff(grp), eng_pk_glen(grp));
    s_pk.h ^= s_pk.sub[grp] ^ s;
    s_pk.sub[grp] = s;
}

/* A small group's new words (n of them, a constant at each call): stored and
 * hashed when they differ. */
static inline u32 eng_pk_set(u32 grp, const u32* t, u32 n)
{
    u32* q = s_pk.w + s_pk_off[grp];
    if (eng_pk_eq(q, t, n)) return 0;
    for (u32 i = 0; i < n; i++) q[i] = t[i];
    eng_pk_rehash(grp);
    return 1;
}

/* The key for this draw's inputs in s_pk; returns how many groups changed. */
static u32 eng_pk_update(const rsx_vertex_layout_plan* layout, const rsx_be_render_state* rs,
                         rsx_be_format rt_fmt, u32 rt_count, int fixed,
                         const eng_vp_memo* vpi, const eng_fp_memo* fpi)
{
    if (!s_pk.init) {
        eng_pk_build(s_pk.w, layout, rs, rt_fmt, rt_count, fixed, vpi, fpi);
        s_pk.h = 0;
        for (u32 k = 0; k < PK_GROUPS; k++) {
            s_pk.sub[k] = eng_pk_hash(k, s_pk.w + eng_pk_goff(k), eng_pk_glen(k));
            s_pk.h ^= s_pk.sub[k];
        }
        s_pk.rs = *rs;
        s_pk.init = 1;
        s_pk.last = 0;
        return PK_GROUPS;
    }
    u32 changed = 0, t[8];
    eng_pk_prog(t, fixed, vpi, fpi);
    changed += eng_pk_set(PK_G_PROG, t, 7u);
    t[0] = layout->mask; t[1] = layout->stride;
    changed += eng_pk_set(PK_G_LAYOUT, t, 2u);
    eng_pk_surf(t, rt_fmt, rt_count);
    changed += eng_pk_set(PK_G_SURF, t, 5u);
    t[0] = rsx_dsp_reg(&g.rsx, 0x1478u);
    changed += eng_pk_set(PK_G_CLIP, t, 1u);
    eng_pk_vtex(t);
    changed += eng_pk_set(PK_G_VTEX, t, 8u);
#if !defined(ENG_PM_DROP_RS) && !defined(ENG_PK_RS_STALE)
    /* The decoded state whole first (all u32): the key's fields are most of it. */
    _Static_assert(sizeof(rsx_be_render_state) % 4u == 0, "the render state is words");
    if (!eng_pk_eq((const u32*)rs, (const u32*)&s_pk.rs, (u32)(sizeof *rs / 4u))) {
        s_pk.rs = *rs;
        u32 r[PK_RS_WORDS];
        eng_pk_rs(r, rs);
        u32* q = s_pk.w + PK_OFF_RS;
        if (!eng_pk_eq(q, r, PK_RS_WORDS)) { memcpy(q, r, sizeof r); eng_pk_rehash(PK_G_RS); changed++; }
    }
#endif
#ifndef ENG_PM_DROP_TEX
    const u32 sampled = fixed ? 0 : fpi->sampled;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        const u32* r = &g.rsx.regs[(0x1A00u + u * 0x20u) >> 2];
        u32* q = s_pk.w + PK_OFF_UNIT + u * PK_UNIT_WORDS;
        if ((r[3] >> 31) || ((sampled >> u) & 1u)) {
            const u32 ctl = g.rsx.regs[(0x1840u + u * 4u) >> 2];
#ifdef ENG_PK_UNIT_STALE
            if (q[0] == 1u) continue;
#endif
            if (q[0] == 1u && q[9] == ctl && eng_pk_eq(q + 1, r, 8u)) continue;
            q[0] = 1u;
            memcpy(q + 1, r, 32u);
            q[9] = ctl;
            s_pk.w[PK_OFF_UNITS] |= 1u << u;
        } else {
            if (!q[0]) continue;
            memset(q, 0, PK_UNIT_WORDS * 4u);
            s_pk.w[PK_OFF_UNITS] &= ~(1u << u);
        }
        eng_pk_rehash(PK_G_UNIT0 + u);
        changed++;
    }
#endif
    return changed;
}

/* Does entry k hold the key in s_pk? Every word but those of the units not
 * counted, which are 0 in both when the counted units match. */
static int eng_pk_match(u32 k)
{
    const u32* e = s_pkw[k];
    if (!eng_pk_eq(e, s_pk.w, PK_OFF_UNIT)) return 0;     /* the groups but the units, the units counted */
    for (u32 m = s_pk.w[PK_OFF_UNITS]; m; m &= m - 1u) {
        const u32 off = PK_OFF_UNIT + (u32)__builtin_ctz(m) * PK_UNIT_WORDS;
        if (!eng_pk_eq(e + off, s_pk.w + off, PK_UNIT_WORDS)) return 0;
    }
    return 1;
}

/* The entry for the key in s_pk: its answer (pipelines[] + 1), or 0 with
 * s_pk.slot the entry a miss fills (of its pair, the one used longer ago). */
static u32 eng_pk_lookup(void)
{
    const u32 k0 = (u32)s_pk.h & (PK_SLOTS - 2u);
    for (u32 k = k0; k < k0 + 2u; k++)
        if (s_pkh[k].pipe && s_pkh[k].hash == s_pk.h && eng_pk_match(k)) {
            s_pk.slot = k;
            s_pkh[k].used = ++s_pmst.clock;
            return s_pkh[k].pipe;
        }
    s_pk.slot = !s_pkh[k0].pipe ? k0 : !s_pkh[k0 + 1u].pipe ? k0 + 1u
              : (s32)(s_pkh[k0].used - s_pkh[k0 + 1u].used) < 0 ? k0 : k0 + 1u;
    return 0;
}

/* The derivation ended at pipelines[pipe - 1]: remember it in s_pk.slot, or in
 * the check mode compare it with the memo's answer; either way the next draw
 * with the same key may take it. */
static void eng_pk_note(u32 hit, u32 pipe)
{
    const u32 k = s_pk.slot;
    if (hit) {
        if (hit != pipe) {
            s_pmst.wrong++;
            static u32 said;
            if (PS3_LOG_FIRST(said, 16))
                fprintf(stderr, "[rsx engine] pipeline memo: %u remembered, %u derived (groups)\n", hit, pipe);
        }
    } else {
        s_pkh[k].hash = s_pk.h;
        s_pkh[k].pipe = pipe;
        s_pkh[k].used = ++s_pmst.clock;
        memcpy(s_pkw[k], s_pk.w, sizeof s_pkw[k]);
    }
    s_pk.last = hit ? hit : pipe;
    s_pk.last_slot = k;
}

/* The derivation's answer to whichever memo is on. */
static void eng_pm_answer(eng_pm_entry* e, u64 h, const u32* w, u32 n, u32 hit, u32 pipe)
{
    if (s_pk_mode) eng_pk_note(hit, pipe);
    else eng_pm_note(e, h, w, n, hit, pipe);
}

/* Mode 2: the kept key against the key built whole. */
static void eng_pk_check(const rsx_vertex_layout_plan* layout, const rsx_be_render_state* rs,
                         rsx_be_format rt_fmt, u32 rt_count, int fixed,
                         const eng_vp_memo* vpi, const eng_fp_memo* fpi)
{
    u32 w[PK_WORDS];
    eng_pk_build(w, layout, rs, rt_fmt, rt_count, fixed, vpi, fpi);
    u64 h = 0;
    for (u32 k = 0; k < PK_GROUPS; k++) h ^= eng_pk_hash(k, w + eng_pk_goff(k), eng_pk_glen(k));
    if (h == s_pk.h && !memcmp(w, s_pk.w, sizeof w)) return;
    s_pk.stale++;
    static u32 said;
    if (PS3_LOG_FIRST(said, 16)) {
        u32 k = 0;
        while (k < PK_GROUPS && !memcmp(w + eng_pk_goff(k), s_pk.w + eng_pk_goff(k), eng_pk_glen(k) * 4u)) k++;
        fprintf(stderr, "[rsx engine] pipeline memo: the key kept by groups differs from the whole"
                        " build (group %u, units %s, hash %s)\n", k,
                w[PK_OFF_UNITS] == s_pk.w[PK_OFF_UNITS] ? "same" : "differ", h == s_pk.h ? "same" : "differs");
    }
}

static u32 eng_pipeline_get(const rsx_vertex_layout_plan* layout,
                            const rsx_be_render_state* rs,
                            rsx_be_format rt_fmt, u32 rt_count, int* out_fixed,
                            u32* out_tex_used, u64* out_fp_hash)
{
    *out_fixed = 1;
    *out_tex_used = 0;
    *out_fp_hash = 0;
    const u8* vp_uc = NULL;
    const u8* fp_uc = NULL;
    u32 vp_instrs = 0, fp_size = 0;
    /* No resident program pair means the built-in one; see kEngFixedVS. */
    const eng_vp_memo* vpi = NULL;
    const eng_fp_memo* fpi = NULL;
    const int fixed = !eng_guest_programs_ex(&vp_uc, &vp_instrs, &fp_uc, &fp_size, &vpi, &fpi);
    if (eng_ct_on() && !s_ct.timing) eng_ct_key(layout, rs, rt_fmt, rt_count, fixed, vpi, fpi);
    u32 pmw[ENG_PM_WORDS], pmn = 0, pm_hit = 0;
    u64 pmh = 0;
    eng_pm_entry* pme = NULL;
    const int pm = eng_pm_mode();
    if (pm) {
        const u64 c0 = s_ct.every > 0 ? eng_ct_ticks() : 0;
        if (s_pk_mode) {
            const u32 changed = eng_pk_update(layout, rs, rt_fmt, rt_count, fixed, vpi, fpi);
            if (pm == 2) eng_pk_check(layout, rs, rt_fmt, rt_count, fixed, vpi, fpi);
            if (s_ct.every > 0) s_ct.cyc_upd += eng_ct_ticks() - c0;
            /* The previous draw's key: its answer, still in that entry. */
            const int same = !changed && s_pk.last && s_pkh[s_pk.last_slot].pipe == s_pk.last;
            if (s_ct.every > 0) s_ct.n_same += same ? 1u : 0u;
            if (same) { pm_hit = s_pk.last; s_pk.slot = s_pk.last_slot; s_pkh[s_pk.slot].used = ++s_pmst.clock; }
            else pm_hit = eng_pk_lookup();
            s_pk.last = pm_hit;        /* a miss: none until the derivation notes one */
            s_pk.last_slot = s_pk.slot;
        } else {
            pmn = eng_pm_key(pmw, layout, rs, rt_fmt, rt_count, fixed, vpi, fpi, &pmh);
            if (s_ct.every > 0) s_ct.cyc_upd += eng_ct_ticks() - c0;
            eng_pm_entry* pair = &s_pm[pmh & (ENG_PM_SLOTS - 2u)];
            for (u32 i = 0; i < 2u && !pm_hit; i++)
                if (pair[i].pipe && pair[i].hash == pmh && pair[i].n == pmn &&
                    !memcmp(pair[i].w, pmw, pmn * 4u)) {
                    pme = &pair[i];
                    pm_hit = pme->pipe;
                }
            /* A new key replaces the entry of its pair used longer ago. */
            if (!pm_hit)
                pme = !pair[0].pipe ? &pair[0] : !pair[1].pipe ? &pair[1]
                    : (s32)(pair[0].used - pair[1].used) < 0 ? &pair[0] : &pair[1];
            else pme->used = ++s_pmst.clock;
        }
        if (s_ct.every > 0) { s_ct.cyc_key += eng_ct_ticks() - c0; s_ct.n_key++; }
        if (pm_hit) s_pmst.hits++; else s_pmst.misses++;
        if (pm == 2 && !((s_pmst.hits + s_pmst.misses) & 0x3FFFFu))
            fprintf(stderr, "[rsx engine] pipeline memo: %u hits, %u misses, %u wrong\n",
                    s_pmst.hits, s_pmst.misses, s_pmst.wrong);
        if (pm_hit && pm == 1) {
            g.fp_constants.count = 0;
            if (!fixed) {
                if (!fpi->consts_ok) return 0;
                g.fp_constants.count = fpi->consts->count;
                memcpy(g.fp_constants.values, fpi->consts->values, fpi->consts->count * 16u);
            }
            const eng_pipeline* p = &g.pipelines[pm_hit - 1u];
            *out_fixed = p->fixed;
            *out_tex_used = p->tex_used | (u32)p->srgb_units << 16;
            *out_fp_hash = p->fp_hash;
            return p->handle;
        }
    }
    /* Every unit's registers, decoded once for the loops below. */
    rsx_dsp_texture tx[RSX_DSP_NUM_TEXTURES];
    if (!fixed) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) eng_get_tex(u, &tx[u]);

    const u32 fp_ctrl  = rsx_dsp_shader_control(&g.rsx);
    const u32 srgb_output = !fixed && rsx_fp_srgb_output_enabled(
        rsx_dsp_reg(&g.rsx, 0x1FECu), fp_ctrl,
        rsx_dsp_reg(&g.rsx, 0x0208u) & 0x1Fu);
    const u32 rop_rounding = !fixed && eng_rop_rounding(rsx_dsp_reg(&g.rsx, 0x0208u) & 0x1Fu);
    const u32 cube_mask = eng_cube_mask();
    const u32 vol_mask = eng_volume_mask();
    const u32 vtex_mask = eng_vtex_mask();
    /* BRB/CLB outcomes are baked into the program: the branch bits are
     * identity only for a program that tests them. */
    const int vp_branch_bits_used = !fixed && vpi->branch_bits_used;
    const u32 vp_branch_bits = vp_branch_bits_used ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0;
    const u32 ucp = fixed ? 0 : eng_user_clip_key();

    rsx_fp_shadow_desc shadow[RSX_DSP_NUM_TEXTURES] = {{0}};
    u32 shadow_mask = 0;
    const u32 sampled_units = fixed ? 0 : fpi->sampled;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        if (!(sampled_units & (1u << u))) continue;
        const rsx_dsp_texture t = tx[u];
        rsx_fp_shadow_desc_from_texture(&shadow[u], t.format, t.dimension,
            t.cubemap, t.mipmaps, t.filter, t.wrap, t.control0);
        if (shadow[u].enabled) shadow_mask |= 1u << u;
    }
    u8 gamma_masks[RSX_DSP_NUM_TEXTURES] = {0};
    if (!fixed) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        const rsx_dsp_texture t = tx[u];
        if (t.enabled) gamma_masks[u] = rsx_texture_gamma_mask(t.format, t.remap, t.filter, t.wrap);
    }
    u32 gamma_units = 0;
    if (!fixed) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
        if (gamma_masks[u] && ((fpi->gamma_units >> u) & 1u)) gamma_units |= 1u << u;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
        if (!(gamma_units & (1u << u))) gamma_masks[u] = 0;
    /* Gamma of exactly R, G and B through an identity crossbar, on a format
     * with an sRGB form, read from guest memory: decoded per texel by the
     * sampler, before filtering, not in the program after it. RPCS3's rule
     * (VKDraw.cpp: hw_SRGB_possible, and only for a shader_read upload): a
     * texture that is a colour or depth target keeps the decode in the
     * program, after filtering, the darker result. */
    u32 rms_mask = 0, rms_mag = 0, rms_dims[16] = {0};
    if (!fixed && eng_rpcs3_ms_sampling()) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        if (!(sampled_units & (1u << u))) continue;
        const rsx_dsp_texture t = tx[u];
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == t.location &&
                g.surfaces[i].offset == t.offset && g.surfaces[i].aa_grid > 0x101u) {
                rms_mask |= 1u << u;
                if (((t.filter >> 24) & 7u) == 2u) rms_mag |= 1u << u;
                rms_dims[u] = t.width | t.height << 16;
                break;
            }
    }
    u16 srgb_units = 0;
    if (g.be->srgb_view) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        if (gamma_masks[u] != 7u) continue;
        const rsx_dsp_texture t = tx[u];
        const u32 base = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
        if ((t.remap & 0xFFFFu) != 0xAAE4u ||
            (base != RSX_TEX_FMT_A8R8G8B8 && base != RSX_TEX_FMT_DXT1 &&
             base != RSX_TEX_FMT_DXT23 && base != RSX_TEX_FMT_DXT45))
            continue;
        int target = 0;
        for (u32 i = 0; i < g.n_surfaces && !target; i++)
            target = g.surfaces[i].handle && g.surfaces[i].location == t.location &&
                     g.surfaces[i].offset == t.offset;
        for (u32 i = 0; i < g.n_zdepths && !target; i++)
            target = g.zdepths[i].handle && g.zdepths[i].location == t.location &&
                     g.zdepths[i].offset == t.offset;
        if (target) continue;
        srgb_units |= (u16)(1u << u);
        gamma_masks[u] = 0;
    }
    /* Texture sign expansion: SET_TEXTURE_ADDRESS's UNSIGNED_REMAP_BIASED
     * asks that every fetch come back re-centred to -1..1. Same rule as
     * gamma: only units the program samples count. */
    u8 expand_masks[RSX_DSP_NUM_TEXTURES] = {0};
    if (!fixed) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        const rsx_dsp_texture t = tx[u];
        if (t.enabled) expand_masks[u] = rsx_texture_expand_mask(t.format, t.remap, t.filter, t.wrap);
    }
    u32 expand_units = 0;
    if (!fixed) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
        if (expand_masks[u] && ((fpi->expand_units >> u) & 1u)) expand_units |= 1u << u;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
        if (!(expand_units & (1u << u))) expand_masks[u] = 0;

    u32 unnorm_dim[RSX_DSP_NUM_TEXTURES][3];
    /* Shadow helpers normalize against the bound resource themselves. Only
     * sampled ordinary UN units need baked dimensions or cache identity. */
    const u32 unnorm_mask = eng_unnorm_units(unnorm_dim) &
        (fixed ? 0xFFFFu : sampled_units) & ~shadow_mask;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++)
        if (!(unnorm_mask & (1u << u)))
            unnorm_dim[u][0] = unnorm_dim[u][1] = unnorm_dim[u][2] = 0;

    g.fp_constants.count = 0;
    if (!fixed) {
        if (!fpi->consts_ok) return 0;
        g.fp_constants.count = fpi->consts->count;
        memcpy(g.fp_constants.values, fpi->consts->values, fpi->consts->count * 16u);
    }

    /* An antialiased target is held at its sample grid; WPOS must still count
     * pixels (rsx_fp_apply_wpos_grid). A backend that rasterizes it
     * multisampled is already in pixels. */
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    const int ms = eng_multisample();
    const u32 wpos_grid[2] = { (sf.aa_sx && !ms) ? sf.aa_sx : 1u, (sf.aa_sy && !ms) ? sf.aa_sy : 1u };
    const int wpos_scaled = !fixed && (wpos_grid[0] > 1u || wpos_grid[1] > 1u);

    /* Identity: the vertex program's own bytes, the fragment program's
     * STRUCTURE (its inline constants are hoisted into the buffered block, so
     * a constant change must not be a new pipeline), the export-width bit of
     * SHADER_CONTROL, the cube and vertex-texture masks, the input layout,
     * and the structural render state. */
    u64 key = 1469598103934665603ull;
    if (fixed) {
        static const u32 fixed_tag = 0x4E464958u;   /* "XIFN" */
        key = eng_fnv1a(&fixed_tag, sizeof fixed_tag, key);
    } else {
        key = vpi->hash;   /* eng_fnv1a of the program from the basis, which key still is */
        if (vp_branch_bits_used) key = eng_fnv1a(&vp_branch_bits, sizeof vp_branch_bits, key);
        if (!fpi->hash) return 0;
        key = eng_fnv1a(&fpi->hash, sizeof fpi->hash, key);
        const u32 fp_ctrl_key = fp_ctrl & 0x4Eu; /* colour width and fragment depth export */
        key = eng_fnv1a(&fp_ctrl_key, sizeof fp_ctrl_key, key);
        if (srgb_output) key = eng_fnv1a(&srgb_output, sizeof srgb_output, key);
        if (rop_rounding) {
            static const char tag[] = "rop8";
            key = eng_fnv1a(tag, sizeof tag, key);
        }
        if (gamma_units) key = eng_fnv1a(gamma_masks, sizeof gamma_masks, key);
        if (srgb_units) key = eng_fnv1a(&srgb_units, sizeof srgb_units, key);
        if (rms_mask) { const u32 rk[3] = { 0x524D5331u, rms_mask, rms_mag }; key = eng_fnv1a(rk, sizeof rk, key);
                        key = eng_fnv1a(rms_dims, sizeof rms_dims, key); }
        if (expand_units) key = eng_fnv1a(expand_masks, sizeof expand_masks, key);
        key = eng_fnv1a(&cube_mask, sizeof cube_mask, key);
        if (vol_mask) key = eng_fnv1a(&vol_mask, sizeof vol_mask, key);
        if (shadow_mask) {
            key = eng_fnv1a(&shadow_mask, sizeof shadow_mask, key);
            key = eng_fnv1a(shadow, sizeof shadow, key);
        }
        key = eng_fnv1a(&vtex_mask, sizeof vtex_mask, key);
        if (ucp) key = eng_fnv1a(&ucp, sizeof ucp, key);
        key = eng_fnv1a(&unnorm_mask, sizeof unnorm_mask, key);
        if (unnorm_mask) key = eng_fnv1a(unnorm_dim, sizeof unnorm_dim, key);
        if (wpos_scaled) key = eng_fnv1a(wpos_grid, sizeof wpos_grid, key);
    }
    key = eng_fnv1a(&layout->mask, sizeof layout->mask, key);
    key = eng_fnv1a(&layout->stride, sizeof layout->stride, key);
    key = eng_fnv1a(&rt_fmt, sizeof rt_fmt, key);
    /* How many colour attachments the pass will have is pipeline identity:
     * a host API matches the two against each other. */
    key = eng_fnv1a(&rt_count, sizeof rt_count, key);
    key = rsx_draw_engine_hash_render_state(rs, key);

    u32 slot = eng_pipeline_slot(key);
    for (; g.pipeline_index[slot]; slot = (slot + 1u) & (ENG_PIPELINE_INDEX - 1u)) {
        const eng_pipeline* p = &g.pipelines[g.pipeline_index[slot] - 1u];
        if (p->key == key) {
            eng_pm_answer(pme, pmh, pmw, pmn, pm_hit, g.pipeline_index[slot]);
            *out_fixed = p->fixed;
            *out_tex_used = p->tex_used | (u32)p->srgb_units << 16;
            *out_fp_hash = p->fp_hash;
            return p->handle;
        }
    }
    if (g.n_pipelines >= ENG_MAX_PIPELINES) return 0;

    u32 handle = 0;
    int vi = 1, fi = 1;
    u32 nconst = 0;
    if (fixed) {
        snprintf(s_vs_hlsl, sizeof s_vs_hlsl, "%s", kEngFixedVS);
        snprintf(s_ps_hlsl, sizeof s_ps_hlsl, "%s", kEngFixedPS);
    } else {
        rsx_vp_set_branch_bits(vp_branch_bits);
        vi = rsx_vp_decompile_compact_ex(vp_uc, vp_instrs * 16u, vtex_mask,
                                         layout->mask, s_vs_hlsl,
                                         sizeof s_vs_hlsl);
        if (vi > 0 && ucp && rsx_vp_apply_user_clip(s_vs_hlsl, sizeof s_vs_hlsl, ucp) < 0) {
            vi = -1;
            static u32 said;
            if (PS3_LOG_FIRST(said, 8))
                fprintf(stderr, "[rsx engine] user clip planes 0x%06X: vertex program text not in the"
                                " decompiler's form, draw skipped\n", rsx_dsp_reg(&g.rsx, 0x1478u));
        }
        fi = rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(fp_uc, fp_size, fp_ctrl, cube_mask, vol_mask,
                shadow_mask ? shadow : NULL, gamma_masks, expand_units ? expand_masks : NULL,
                s_ps_hlsl, sizeof s_ps_hlsl, &nconst);
        if (fi > 0 && nconst != g.fp_constants.count) fi = -1;
        if (fi > 0 && wpos_scaled &&
            rsx_fp_apply_wpos_grid(s_ps_hlsl, sizeof s_ps_hlsl, wpos_grid[0], wpos_grid[1]) < 0)
            fi = -1;
        if (fi > 0 && rms_mask &&
            eng_apply_rpcs3_ms_sampling(s_ps_hlsl, sizeof s_ps_hlsl, rms_mask, rms_mag, rms_dims) < 0)
            fi = -1;
        if (fi > 0 && rsx_fp_apply_unnorm_scale(s_ps_hlsl, sizeof s_ps_hlsl, unnorm_mask,
                                                (const u32 (*)[3])unnorm_dim, cube_mask,
                                                vol_mask) < 0)
            fi = -1;
        if (fi > 0 && srgb_output &&
            rsx_fp_apply_srgb_output(s_ps_hlsl, sizeof s_ps_hlsl) < 0)
            fi = -1;
        if (fi > 0 && rop_rounding &&
            rsx_fp_apply_output_rounding(s_ps_hlsl, sizeof s_ps_hlsl) < 0)
            fi = -1;
        if (fi > 0 && rs->alpha_test_enable &&
            rsx_fp_apply_alpha_test_buffered(s_ps_hlsl, sizeof s_ps_hlsl,
                                             rs->alpha_func) < 0)
            fi = -1;
    }
    if (vi > 0 && !layout->stride && rsx_vp_apply_shader_fetch(s_vs_hlsl, sizeof s_vs_hlsl) < 0)
        vi = -1;
    if (vi > 0 && fi > 0)
        handle = g.be->pipeline_create(g.be->user, s_vs_hlsl, s_ps_hlsl, rs,
                                       layout, layout->stride, rt_fmt, rt_count);
    if (s_fs.on > 0 && vi > 0 && fi > 0) s_fs.pipelines++;
    const u64 fp_hash = fixed ? 0 : eng_fp_debug_hash(fp_uc, fp_size);
    /* RSX_ENGINE_SHADER_DUMP=<existing dir>: each new pipeline's two programs
     * as <dir>/pipe<handle>.vs.hlsl and .ps.hlsl, the handle being the one
     * RSX_ENGINE_PASS_DUMP's index names, and a guest fragment program's own
     * ucode as .fp.bin with its address and debug hash (the value
     * RSX_FP_DEBUG, RSX_ENGINE_SKIP_FP and RSX_ENGINE_REGDUMP_FP take) in
     * .fp.txt. A failed pipeline is pipe0. */
    {
        const char* dir = getenv("RSX_ENGINE_SHADER_DUMP");
        if (dir && *dir) {
            char path[1024];
            FILE* f;
            snprintf(path, sizeof path, "%s/pipe%u.vs.hlsl", dir, handle);
            if ((f = fopen(path, "w"))) { fputs(s_vs_hlsl, f); fclose(f); }
            snprintf(path, sizeof path, "%s/pipe%u.ps.hlsl", dir, handle);
            if ((f = fopen(path, "w"))) { fputs(s_ps_hlsl, f); fclose(f); }
            if (!fixed && fp_uc && fp_size) {
                u32 fp_loc = 0;
                const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
                snprintf(path, sizeof path, "%s/pipe%u.fp.bin", dir, handle);
                if ((f = fopen(path, "wb"))) { fwrite(fp_uc, 1, fp_size, f); fclose(f); }
                snprintf(path, sizeof path, "%s/pipe%u.fp.txt", dir, handle);
                if ((f = fopen(path, "w"))) {
                    fprintf(f, "location %u offset 0x%08X size %u ctrl 0x%08X\n"
                               "fp %016llx\n",
                            fp_loc, fp_off, fp_size, fp_ctrl,
                            (unsigned long long)fp_hash);
                    fclose(f);
                }
            }
        }
    }
    { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 32))
        fprintf(stderr, "[rsx engine] pipeline %016llx: %s vp %d, fp %d,"
                        " %u constants, fp %016llx -> %s\n",
                (unsigned long long)key, fixed ? "built-in" : "guest",
                vi, fi, nconst, (unsigned long long)fp_hash,
                handle ? "ok" : "FAILED (draw dropped)"); }

    g.pipelines[g.n_pipelines].key = key;
    g.pipelines[g.n_pipelines].fp_hash = fp_hash;
    g.pipelines[g.n_pipelines].handle = handle;
    g.pipelines[g.n_pipelines].fixed = (u8)fixed;
    g.pipelines[g.n_pipelines].tex_used =
        (u16)(fixed ? 0xFFFFu : eng_sampled_units(s_ps_hlsl));
    g.pipelines[g.n_pipelines].srgb_units = srgb_units;
    *out_tex_used = g.pipelines[g.n_pipelines].tex_used | (u32)srgb_units << 16;
    *out_fp_hash = fp_hash;
    g.pipeline_index[slot] = (u16)(g.n_pipelines + 1u);
    g.n_pipelines++;
    eng_pm_answer(pme, pmh, pmw, pmn, pm_hit, g.n_pipelines);
    *out_fixed = fixed;
    return handle;
}

/* ---- draw accumulation --------------------------------------------------- */

static void eng_vcache_return(void);

static void dc_reset(void)
{
    eng_vcache_return();
    dc.n_arr = dc.n_idx = dc.n_packets = 0;
    dc.n_refs = dc.n_source_refs = dc.n_verts = dc.n_cuts = 0;
    dc.refs_remapped = 0;
    dc.shader_fetch = 0;
    dc.fetch_ok = 1;
    dc.geo_gen = 0;
    dc.inl = NULL;
    dc.inl_bytes = 0;
    dc.n_immediate = 0;
}

static int dc_push_ref(u32 vertex_id, u32 base_index)
{
    if (dc.n_refs >= dc.cap_refs) {
        const u32 next = dc.cap_refs ? dc.cap_refs * 2u : 4096u;
        rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs,
                                                     (size_t)next * sizeof(*r));
        if (!r) return 0;
        dc.refs = r;
        dc.cap_refs = next;
    }
    dc.refs[dc.n_refs].vertex_id = vertex_id;
    dc.refs[dc.n_refs].base_index = base_index;
    dc.n_refs++;
    return 1;
}

/* Room for `more` references past dc.n_refs, grown as dc_push_ref grows. */
static int dc_reserve_refs(u32 more)
{
    const u64 want = (u64)dc.n_refs + more;
    if (want <= dc.cap_refs) return 1;
    if (want > 0xFFFFFFFFull) return 0;
    u64 next = dc.cap_refs ? dc.cap_refs : 4096u;
    while (next < want) next *= 2u;
    if (next > 0xFFFFFFFFull) next = want;
    rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs, (size_t)next * sizeof(*r));
    if (!r) return 0;
    dc.refs = r;
    dc.cap_refs = (u32)next;
    return 1;
}

/* A run of big-endian indices appended as references in one pass: the
 * capacity is reserved up front and the loop works on locals, which the
 * per-index dc_push_ref (reloading dc after every store) could not. A
 * restart sentinel still cuts the strip where it stands. */
static int dc_push_index_run(const u8* run, u32 count, int is_u32, u32 base_index,
                             int restart_en, u32 restart_val)
{
    if (!dc_reserve_refs(count)) return 0;
    rsx_vertex_ref* out = dc.refs;
    u32 n = dc.n_refs;
    if (is_u32) {
        for (u32 i = 0; i < count; i++) {
            const u8* p = run + (size_t)i * 4u;
            const u32 index = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
            if (restart_en && index == restart_val) {
                dc.n_refs = n;
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) return 0;
                continue;
            }
            out[n].vertex_id = index; out[n].base_index = base_index; n++;
        }
    } else if (!restart_en) {
        for (u32 i = 0; i < count; i++) {
            out[n + i].vertex_id = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
            out[n + i].base_index = base_index;
        }
        n += count;
    } else {
        for (u32 i = 0; i < count; i++) {
            const u32 index = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
            if (index == restart_val) {
                dc.n_refs = n;
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) return 0;
                continue;
            }
            out[n].vertex_id = index; out[n].base_index = base_index; n++;
        }
    }
    dc.n_refs = n;
    return 1;
}

static int dc_reserve_verts(u64 bytes)
{
    if (bytes <= dc.verts_cap) return 1;
    u64 next = dc.verts_cap ? dc.verts_cap : (1u << 20);
    while (next < bytes) next *= 2u;
    u8* v = (u8*)realloc(dc.verts, (size_t)next);
    if (!v) return 0;
    dc.verts = v;
    dc.verts_cap = next;
    return 1;
}

static int dc_reserve_indices(u32 count)
{
    if (count <= g.index_cap) return 1;
    u32 next = g.index_cap ? g.index_cap : 4096u;
    while (next < count) next *= 2u;
    u32* p = (u32*)realloc(g.indices, (size_t)next * sizeof(u32));
    if (!p) return 0;
    g.indices = p;
    g.index_cap = next;
    return 1;
}

/* ---- vertex cache -------------------------------------------------------- */

/* A large DRAW_ARRAYS group whose layout, batches and source bytes match an
 * earlier fetch reuses that fetch's vertices, references and remap instead
 * of expanding them again. WipEout HD's menu particle field is 211k vertices
 * of unchanging data every frame, 34 ms of the RSX thread to expand. The
 * source bytes are hashed in full each time, a mutation detector as for
 * textures (eng_texture_content_hash). A new or changed draw is stored at
 * once, unless its bytes had changed the time before as well: a mesh
 * rewritten every frame costs the hash and never the copy, and one that
 * changes now and then (the menu's next ship) is fetched once, not twice. The entry's buffers are lent to dc for
 * the draw and taken back at the next dc_reset. Each fill has a generation,
 * which tags the draw for the backend (geometry_tag), the fill's own draw and
 * every hit: one that keeps the tagged bytes on the GPU uploads them once per
 * fill, from the fill's draw, not every frame.
 * A fill builds its references and vertices in the entry's own buffers, lent
 * to dc from the lookup on as a hit lends them, so nothing is copied into the
 * entry; its vertex buffer grows with half as much again to spare. (Fetched
 * in dc's buffers and copied, with the entry's buffer reallocated a little
 * larger at each new cloud, the menu's fill spent 3-7 ms in the copy and its
 * page faults.)
 * PS3RECOMP_ENG_VCACHE=0 turns it off. */
#define ENG_VCACHE_MIN_REFS 4096u
#define ENG_VCACHE_ENTRIES  4u
typedef struct {
    u64 key, content;
    u32 used, filled, last_used;
    int changed;        /* its bytes differed at the last lookup */
    u64 gen;
    u32 n_refs, n_source_refs;
    int refs_remapped;
    u8* verts; u64 verts_cap;
    rsx_vertex_ref* refs; u32 refs_cap;
    u32* occ; u32 occ_cap;
} eng_vcache_entry;
static eng_vcache_entry s_vc[ENG_VCACHE_ENTRIES];
static u32 s_vc_clock;
static u64 s_vc_gen;
static int s_vc_lent = -1;      /* the entry dc holds the buffers of */
static int s_vc_fill = -1;      /* the entry the fetch under way fills */

static void eng_vcache_swap(eng_vcache_entry* e)
{
    u8* v = dc.verts; dc.verts = e->verts; e->verts = v;
    u64 vc = dc.verts_cap; dc.verts_cap = e->verts_cap; e->verts_cap = vc;
    rsx_vertex_ref* r = dc.refs; dc.refs = e->refs; e->refs = r;
    u32 rc = dc.cap_refs; dc.cap_refs = e->refs_cap; e->refs_cap = rc;
    u32* o = dc.ref_remap.occurrence_to_unique;
    dc.ref_remap.occurrence_to_unique = e->occ; e->occ = o;
    u32 oc = dc.ref_remap.occurrence_capacity;
    dc.ref_remap.occurrence_capacity = e->occ_cap; e->occ_cap = oc;
}

static void eng_vcache_return(void)
{
    if (s_vc_lent < 0) return;
    eng_vcache_swap(&s_vc[s_vc_lent]);
    s_vc_lent = -1;
}

static void eng_vcache_free(void)
{
    eng_vcache_return();
    for (u32 i = 0; i < ENG_VCACHE_ENTRIES; i++) {
        free(s_vc[i].verts); free(s_vc[i].refs); free(s_vc[i].occ);
    }
    memset(s_vc, 0, sizeof s_vc);
    s_vc_fill = -1;
}

/* The bytes elements [lo, hi] read through every fetched attribute, merged
 * where attributes share a buffer, hashed. 0 when a range cannot be read. */
typedef struct { u32 loc, start, end; } eng_vrange;
static int eng_vcache_ranges(const rsx_vertex_fetch_plan* plan, u32 lo, u32 hi, eng_vrange* r)
{
    u32 n = 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* f = &plan->attr[attr];
        if (!f->desc.type || !f->desc.size || !f->elem_size) continue;
        const u32 modulo = (plan->divider_mask >> attr) & 1u;
        u32 first, last;
        if (rsx_vertex_freq_plain(f->desc.frequency, modulo)) { first = lo; last = hi; }
        else if (modulo) { first = 0; last = hi < f->desc.frequency - 1u ? hi : f->desc.frequency - 1u; }
        else { first = lo / f->desc.frequency; last = hi / f->desc.frequency; }
        const u64 prefix = rsx_dsp_resolve_vertex_offset(plan->base_offset, f->desc.offset);
        const u64 start = prefix + (u64)first * f->stride;
        const u64 end = prefix + (u64)last * f->stride + f->elem_size;
        if (end > 0x100000000ull) return -1;
        u32 k = 0;
        for (; k < n; k++)
            if (r[k].loc == f->desc.location && start <= r[k].end && end >= r[k].start) {
                if (start < r[k].start) r[k].start = (u32)start;
                if (end > r[k].end) r[k].end = (u32)end;
                break;
            }
        if (k == n) { r[n].loc = f->desc.location; r[n].start = (u32)start; r[n].end = (u32)end; n++; }
    }
    return (int)n;
}
static int eng_vcache_content(const rsx_vertex_fetch_plan* plan, u32 lo, u32 hi, u64* out)
{
    eng_vrange r[RSX_DSP_NUM_VERTEX_ATTR];
    const int nr = eng_vcache_ranges(plan, lo, hi, r);
    if (nr < 0) return 0;
    const u32 n = (u32)nr;
    u64 hash = 1469598103934665603ull;
    for (u32 k = 0; k < n; k++) {
        const u32 bytes = r[k].end - r[k].start;
        const u8* src = eng_guest_ptr(NULL, r[k].loc, r[k].start, bytes);
        if (!src) return 0;
        u32 i = 0;
        for (; i + 8 <= bytes; i += 8) {
            u64 word;
            memcpy(&word, src + i, sizeof word);
            hash = (hash ^ word) * 1099511628211ull;
        }
        for (; i < bytes; i++) hash = (hash ^ src[i]) * 1099511628211ull;
    }
    *out = hash;
    return 1;
}

/* TEMP diagnostic (RSX_ENGINE_FETCH_SLOW, see dc_fetch): what the last
 * eng_vcache_lookup decided. why: 0 not a candidate, 1 hit, 2 new key,
 * 3 content changed (stored), 4 changed again (not stored), 5 unfilled
 * (stored), 6 bytes unreadable. */
static struct { int why; int entry; u64 key, content; u32 lo, hi; } s_vcd;

/* 1: dc now holds the cached draw. 0: fetch as usual (s_vc_fill says
 * whether to store the result). */
static int eng_vcache_lookup(const rsx_vertex_layout_plan* layout, int allow_remap)
{
    static int enabled = -1;
    if (enabled < 0) { const char* e = getenv("PS3RECOMP_ENG_VCACHE"); enabled = !e || atoi(e) != 0; }
    s_vc_fill = -1;
    s_vcd.why = 0;
    if (!enabled || dc.n_idx || dc.inl || !dc.n_arr) return 0;
    u64 total = 0;
    u32 lo = 0xFFFFFFFFu, hi = 0;
    for (u32 b = 0; b < dc.n_arr; b++) {
        if (!dc.arr[b].count) continue;
        total += dc.arr[b].count;
        if (dc.arr[b].first < lo) lo = dc.arr[b].first;
        const u64 last = (u64)dc.arr[b].first + dc.arr[b].count - 1u;
        if (last > hi) hi = last > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)last;
    }
    if (total < ENG_VCACHE_MIN_REFS || hi > 0x000FFFFFu) return 0;

    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
    u64 key = eng_fnv1a(&allow_remap, sizeof allow_remap, 1469598103934665603ull);
    key = eng_fnv1a(&layout->stride, sizeof layout->stride, key);
    key = eng_fnv1a(&layout->count, sizeof layout->count, key);
    key = eng_fnv1a(layout->attrs, layout->count, key);
    key = eng_fnv1a(&dc.fetch_plan.base_offset, sizeof dc.fetch_plan.base_offset, key);
    key = eng_fnv1a(&dc.fetch_plan.divider_mask, sizeof dc.fetch_plan.divider_mask, key);
    for (u32 slot = 0; slot < layout->count; slot++) {
        const rsx_vertex_fetch_attr* f = &dc.fetch_plan.attr[layout->attrs[slot]];
        key = eng_fnv1a(&f->desc, sizeof f->desc, key);
        key = eng_fnv1a(&f->stride, sizeof f->stride, key);
        /* A default reaches the vertices only where nothing is decoded (an
         * inline draw or an unreadable array never gets here). WipEout HD's
         * menu changes the defaults of its particle field's array attributes
         * every frame while the backdrop fades in: keyed anyway, 211k
         * vertices missed for ~15 frames, 15-20 ms each. */
        if (rsx_vertex_attr_uses_default(f))
            key = eng_fnv1a(f->default_value, sizeof f->default_value, key);
    }
    key = eng_fnv1a(dc.arr, dc.n_arr * (u32)sizeof(*dc.arr), key);
    u64 content;
    s_vcd.key = key; s_vcd.lo = lo; s_vcd.hi = hi; s_vcd.content = 0; s_vcd.entry = -1;
    if (!eng_vcache_content(&dc.fetch_plan, lo, hi, &content)) { s_vcd.why = 6; return 0; }
    s_vcd.content = content;

    eng_vcache_entry* e = NULL;
    for (u32 i = 0; i < ENG_VCACHE_ENTRIES; i++)
        if (s_vc[i].used && s_vc[i].key == key) { e = &s_vc[i]; break; }
    if (!e) {
        e = &s_vc[0];
        for (u32 i = 1; i < ENG_VCACHE_ENTRIES; i++)
            if (!s_vc[i].used || (e->used && s_vc[i].last_used < e->last_used)) e = &s_vc[i];
        e->used = 1; e->key = key; e->content = content; e->filled = 0;
        e->changed = 1;
        e->last_used = ++s_vc_clock;
        s_vc_fill = (int)(e - s_vc);
        s_vcd.why = 2; s_vcd.entry = (int)(e - s_vc);
        return 0;
    }
    e->last_used = ++s_vc_clock;
    s_vcd.entry = (int)(e - s_vc);
    if (e->content != content) {
        e->content = content;
        e->filled = 0;
        if (!e->changed) s_vc_fill = (int)(e - s_vc);
        s_vcd.why = e->changed ? 4 : 3;
        e->changed = 1;
        return 0;
    }
    e->changed = 0;
    if (!e->filled) { s_vc_fill = (int)(e - s_vc); s_vcd.why = 5; return 0; }
    s_vcd.why = 1;

    eng_vcache_swap(e);
    s_vc_lent = (int)(e - s_vc);
    dc.layout = *layout;
    dc.n_refs = e->n_refs;
    dc.n_source_refs = e->n_source_refs;
    dc.refs_remapped = e->refs_remapped;
    dc.n_verts = e->n_refs;
    dc.geo_gen = e->gen;
    return 1;
}

/* After a lookup that chose an entry to fill: dc takes the entry's buffers,
 * so the references, the remap and the vertices are built in them. They go
 * back to the entry at the next dc_reset, as a hit's do.
 * RSX_ENGINE_VCACHE_FILL_CONTROL (test_engine_vcache_fill.c's control): the
 * fill is built in dc's buffers and nothing reaches the entry. */
static void eng_vcache_lend_fill(void)
{
#ifndef RSX_ENGINE_VCACHE_FILL_CONTROL
    if (s_vc_fill < 0) return;
    eng_vcache_return();
    eng_vcache_swap(&s_vc[s_vc_fill]);
    s_vc_lent = s_vc_fill;
#endif
}

/* Room for a fill's vertices in the lent entry buffer. What it held is
 * not needed (another draw's, or stale), so a buffer too small is replaced
 * rather than reallocated, with half as much again to spare: the menu's
 * clouds differ by a few thousand vertices and by one attribute (4 or 5)
 * from fill to fill. */
static int eng_vcache_reserve_fill(u64 bytes)
{
    if (bytes <= dc.verts_cap) return 1;
    const u64 want = (bytes + bytes / 2u + 0xFFFFFu) & ~(u64)0xFFFFF;
    free(dc.verts);
    dc.verts = (u8*)malloc((size_t)want);
    dc.verts_cap = dc.verts ? want : 0;
    return dc.verts != NULL;
}

/* The fetch just made, built in the buffers of the entry eng_vcache_lookup
 * chose (eng_vcache_lend_fill), is that entry's from now on. */
static void eng_vcache_store(void)
{
    if (s_vc_fill < 0) return;
    eng_vcache_entry* e = &s_vc[s_vc_fill];
    s_vc_fill = -1;
#ifndef RSX_ENGINE_VCACHE_FILL_CONTROL
    if (s_vc_lent != (int)(e - s_vc)) return;
#endif
    e->n_refs = dc.n_refs;
    e->n_source_refs = dc.n_source_refs;
    e->refs_remapped = dc.refs_remapped;
    e->gen = ++s_vc_gen;
    e->filled = 1;
    /* The fill's own draw carries the generation its hits will: a backend
     * that keeps tagged bytes takes them from this draw, so they cross to
     * the GPU once (untagged, the fill went through the draw ring and the
     * next frame's hit uploaded the same bytes again: 13-17 MB twice in
     * two frames for WipEout HD's menu particle field). */
#ifndef RSX_ENGINE_VCACHE_TAG_FILL_CONTROL   /* test_engine_vcache_fill.c's control: fills untagged */
    dc.geo_gen = e->gen;
#endif
}

/* Whether this group's references are DRAW_ARRAYS batches that name each
 * vertex once: ranges ascending and apart. */
static int dc_arrays_unique(void)
{
    if (dc.n_idx) return 0;
    u64 end = 0;
    for (u32 b = 0; b < dc.n_arr; b++) {
        if (!dc.arr[b].count) continue;
        if ((u64)dc.arr[b].first < end) return 0;
        end = (u64)dc.arr[b].first + dc.arr[b].count;
    }
    return 1;
}

/* RSX_ENGINE_SHADER_FETCH (default on, where the backend takes it; 0 off):
 * the vertex shader reads the guest's vertex bytes itself, so the CPU copies
 * the source ranges and writes indices, and neither collapses repeated
 * references nor converts a vertex (RPCS3's approach). */
static int eng_shader_fetch_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_ENGINE_SHADER_FETCH"); on = !e || *e != '0'; }
    return on && g.be->shader_fetch && g.be->shader_fetch(g.be->user);
}

static void eng_fts_note(u32 lo, u32 hi)
{
    static rsx_fss fss;
    eng_vrange r[RSX_DSP_NUM_VERTEX_ATTR];
    const int n = eng_vcache_ranges(&dc.fetch_plan, lo, hi, r);
    if (n <= 0) return;
    rsx_fss_counts d = { 0 };
    for (int k = 0; k < n; k++) {
        const u32 bytes = r[k].end - r[k].start;
        const u8* src = eng_guest_ptr(NULL, r[k].loc, r[k].start, bytes);
        if (!src) return;
        rsx_fss_counts c = { 0 };
        rsx_fss_span(&fss, r[k].loc != 0, r[k].start, src, bytes, g.frames, &c);
        rsx_fss_counts* t[3] = { &d, &s_fts.tot, &s_fts.loc[r[k].loc != 0] };
        for (int j = 0; j < 3; j++) {
            t[j]->bytes += c.bytes; t[j]->blk += c.blk; t[j]->fixed += c.fixed;
            t[j]->dup += c.dup; t[j]->changed += c.changed; t[j]->fresh += c.fresh;
        }
        s_fts.spans++;
        if (c.blk && c.fixed + c.dup == c.blk) { s_fts.spans_fixed++; s_fts.span_fixed_bytes += c.bytes; }
    }
    const u64 same = d.fixed + d.dup;
    s_fts.draws++;
    if (n == 1) s_fts.one++;
    if (!d.blk) s_fts.small++;
    else if (same == d.blk) { s_fts.all_fixed++; s_fts.all_fixed_bytes += d.bytes; }
    else if (!same) s_fts.none++;
    else { s_fts.mixed++; s_fts.mixed_same += same; s_fts.mixed_blk += d.blk; }
}

/* RSX_ENGINE_FETCH_STATS: classifies the shader-fetch build just made. */
static void eng_ft_sf_note(const rsx_vertex_layout_plan* layout, u32 lo, u32 hi, u32 base)
{
    if (eng_fts_on()) eng_fts_note(lo + base, hi + base);
    enum { N = 1u << 15 };
    static struct { u64 key, content; u32 frame; } *tab;
    if (!tab) { tab = calloc(N, sizeof *tab); if (!tab) return; }
    u64 key = eng_fnv1a(&dc.fetch_plan.base_offset, sizeof dc.fetch_plan.base_offset, 1469598103934665603ull);
    key = eng_fnv1a(&dc.fetch_plan.divider_mask, sizeof dc.fetch_plan.divider_mask, key);
    for (u32 slot = 0; slot < layout->count; slot++) {
        const rsx_vertex_fetch_attr* f = &dc.fetch_plan.attr[layout->attrs[slot]];
        key = eng_fnv1a(&f->desc, sizeof f->desc, key);
        key = eng_fnv1a(&f->stride, sizeof f->stride, key);
    }
    const u32 range[3] = { lo, hi, base };
    key = eng_fnv1a(range, sizeof range, key);
    if (!key) key = 1;
    u64 content = 0;
    if (!eng_vcache_content(&dc.fetch_plan, lo + base, hi + base, &content)) return;
    { static int by_content = -1;   /* =2: match by content at any address */
      if (by_content < 0) { const char* e = getenv("RSX_ENGINE_FETCH_STATS_KEY"); by_content = e && *e == 'c'; }
      if (by_content) { key = content ^ ((u64)dc.sf.size << 40); if (!key) key = 1; } }
    s_ft.sf_bytes += dc.sf.size;
    u32 i = (u32)(key >> 20) & (N - 1u);
    for (u32 probe = 0; probe < 16u; probe++, i = (i + 1u) & (N - 1u)) {
        if (tab[i].key == key) {
            if (tab[i].frame == g.frames && tab[i].content == content) s_ft.sf_dup += dc.sf.size;
            else if (tab[i].content == content) s_ft.sf_static += dc.sf.size;
            break;
        }
        if (!tab[i].key) break;
    }
    tab[i].key = key; tab[i].content = content; tab[i].frame = g.frames;
}

/* An indexed draw by shader fetch without the reference list: the guest's
 * indices become the host's in one pass (byte order, the restart cuts, the
 * range), and the header's lo is 0 so they need no rebasing. 0: nothing is
 * changed and the draw is fetched the usual way. RSX_ENGINE_SF_DIRECT=0 turns
 * it off (read at init). */
static int s_sf_direct = 1;
static int dc_shader_fetch_indexed(const rsx_vertex_layout_plan* layout)
{
    if (!s_sf_direct || !dc.n_idx || dc.n_arr || s_vc_fill >= 0) return 0;
    u64 ft_t = s_ft.on > 0 ? eng_now_us() : 0;
    rsx_dsp_index_array ia;
    rsx_dsp_get_index_array(&g.rsx, &ia);
    const u32 esz = ia.is_u32 ? 4u : 2u;
    const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
    const u32 restart_val = rsx_dsp_restart_index(&g.rsx);
    const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;
    u64 total = 0;
    for (u32 b = 0; b < dc.n_idx; b++) total += dc.idx[b].count;
    if (!total || total > 0x7FFFFFFFu) return 0;
    if (total > dc.sf_occ_cap) {
        u32* o = (u32*)realloc(dc.sf_occ, (size_t)total * sizeof(u32));
        if (!o) return 0;
        dc.sf_occ = o;
        dc.sf_occ_cap = (u32)total;
    }
    u32* const ids = dc.sf_occ;
    const u32 cuts0 = dc.n_cuts;
    u32 n = 0, lo = 0xFFFFFFFFu, hi = 0;
    for (u32 b = 0; b < dc.n_idx; b++) {
        const u32 count = dc.idx[b].count;
        if (!count) continue;
        const u64 start = (u64)ia.offset + (u64)dc.idx[b].first * esz;
        const u64 bytes = (u64)count * esz;
        const u8* run = start + bytes <= 0x100000000ull
            ? eng_guest_ptr(NULL, ia_loc, (u32)start, (u32)bytes) : NULL;
        if (!run) { dc.n_cuts = cuts0; return 0; }
        if (!ia.is_u32 && !restart_en) {
            for (u32 i = 0; i < count; i++) {
                u16 w; memcpy(&w, run + 2u * i, 2);
                const u32 v = __builtin_bswap16(w);
                ids[n + i] = v;
                lo = v < lo ? v : lo;
                hi = v > hi ? v : hi;
            }
            n += count;
            continue;
        }
        for (u32 i = 0; i < count; i++) {
            u32 v;
            if (ia.is_u32) { memcpy(&v, run + 4u * i, 4); v = __builtin_bswap32(v); }
            else { u16 w; memcpy(&w, run + 2u * i, 2); v = __builtin_bswap16(w); }
            if (restart_en && v == restart_val) {
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) { dc.n_cuts = cuts0; return 0; }
                continue;
            }
            ids[n++] = v;
            lo = v < lo ? v : lo;
            hi = v > hi ? v : hi;
        }
    }
    if (!n) { dc.n_cuts = cuts0; return 0; }
    eng_ft_lap(FT_REFS, &ft_t);
    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
    const u32 base = rsx_dsp_vertex_data_base_index(&g.rsx);
    const u64 limit = (4ull << 20) + (u64)n * 64u;
    static int stage = -1;
    if (stage < 0) { const char* e = getenv("RSX_ENGINE_VERTEX_STAGE"); stage = !e || *e != '0'; }
    dc.sf.stage = stage ? g.be->vertex_stage : NULL;
    dc.sf.stage_user = g.be->user;
    dc.sf.raw_ids = 1;
    if (!rsx_vertex_shader_fetch_build(&dc.sf, &dc.fetch_plan, lo, hi, base,
                                       limit > (32u << 20) ? (32u << 20) : (u32)limit)) {
        dc.n_cuts = cuts0;
        return 0;
    }
    eng_ft_lap(FT_BUILD, &ft_t);
    if (s_ft.on > 0) { eng_ft_sf_note(layout, lo, hi, base); s_ft.refs += n; s_ft.span += (u64)hi - lo + 1u; }
    dc.n_refs = dc.n_source_refs = n;
    dc.shader_fetch = 1;
    dc.n_verts = hi - lo + 1u;
    return 1;
}

/* The references just built, drawn by shader fetch. 0: fetch on the CPU. */
static int dc_shader_fetch(const rsx_vertex_layout_plan* layout)
{
    if (!dc.n_refs || (dc.n_arr && dc.n_idx) || s_vc_fill >= 0) return 0;
    u64 ft_t = s_ft.on > 0 ? eng_now_us() : 0;
    const rsx_vertex_ref* r = dc.refs;
    u32 lo = 0xFFFFFFFFu, hi = 0;
    for (u32 i = 0; i < dc.n_refs; i++) {
        const u32 v = r[i].vertex_id;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    eng_ft_lap(FT_SCAN, &ft_t);
    const u32 base = dc.n_idx ? rsx_dsp_vertex_data_base_index(&g.rsx) : 0;
    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
    /* A sparse index run would copy what it never reads. */
    const u64 limit = (4ull << 20) + (u64)dc.n_refs * 64u;
    /* RSX_ENGINE_VERTEX_STAGE=0: build in the engine's buffer, as before. */
    static int stage = -1;
    if (stage < 0) { const char* e = getenv("RSX_ENGINE_VERTEX_STAGE"); stage = !e || *e != '0'; }
    dc.sf.stage = stage ? g.be->vertex_stage : NULL;
    dc.sf.stage_user = g.be->user;
    dc.sf.raw_ids = 0;
    if (!rsx_vertex_shader_fetch_build(&dc.sf, &dc.fetch_plan, lo, hi, base,
                                       limit > (32u << 20) ? (32u << 20) : (u32)limit))
        return 0;
    eng_ft_lap(FT_BUILD, &ft_t);
    if (s_ft.on > 0) eng_ft_sf_note(layout, lo, hi, base);
    if (s_ft.on > 0) ft_t = eng_now_us();
    if (dc.n_refs > dc.sf_occ_cap) {
        u32* o = (u32*)realloc(dc.sf_occ, (size_t)dc.n_refs * sizeof(u32));
        if (!o) return 0;
        dc.sf_occ = o;
        dc.sf_occ_cap = dc.n_refs;
    }
    for (u32 i = 0; i < dc.n_refs; i++) dc.sf_occ[i] = r[i].vertex_id - lo;
    eng_ft_lap(FT_OCC, &ft_t);
    dc.shader_fetch = 1;
    dc.n_verts = hi - lo + 1u;
    return 1;
}

/* Turn this group's batches into a reference list, recording a CUT rather
 * than fetching a phantom vertex wherever the restart sentinel appears, then
 * collapse repeated references and fetch each unique vertex once.
 * rsx_live_draw.c's fetch_batches_hoisted (4165-4292). */
static void dc_fetch_body(const rsx_vertex_layout_plan* layout, int allow_remap)
{
    if (dc.n_immediate) {
        /* RSX_ENGINE_IMM_LOG=<n>: the first n immediate-mode draws, one line
         * each: frame, time, vertex count and attribute 0's x/y range (to
         * follow an animated quad from frame to frame). */
        static long imm_log = -1;
        if (imm_log < 0) { const char* e = getenv("RSX_ENGINE_IMM_LOG"); imm_log = e ? atol(e) : 0; }
        if (imm_log > 0) {
            imm_log--;
            float x0 = dc.immediate[0][0][0], x1 = x0, y0 = dc.immediate[0][0][1], y1 = y0;
            for (u32 v = 1; v < dc.n_immediate; v++) {
                const float* p = dc.immediate[v][0];
                if (p[0] < x0) x0 = p[0];
                if (p[0] > x1) x1 = p[0];
                if (p[1] < y0) y0 = p[1];
                if (p[1] > y1) y1 = p[1];
            }
            fprintf(stderr, "[rsx imm] frame %u t %llu n %u x %.6g..%.6g y %.6g..%.6g\n", g.frames,
                    (unsigned long long)eng_now_us(), dc.n_immediate, x0, x1, y0, y1);
        }
        dc.n_source_refs = dc.n_immediate;
        if (!dc_reserve_verts((u64)dc.n_immediate * layout->stride)) {
            dc.fetch_ok = 0;
            return;
        }
        for (u32 v = 0; v < dc.n_immediate; v++)
            for (u32 slot = 0; slot < layout->count; slot++)
                memcpy(dc.verts + (u64)v * layout->stride + slot * 16u,
                       dc.immediate[v][layout->attrs[slot]], 16u);
        dc.n_verts = dc.n_immediate;
        if (eng_ft_on()) { s_ft.draws++; s_ft.imm_draws++; }
        return;
    }
    u64 ft_t = eng_ft_on() ? eng_now_us() : 0;
    if (s_ft.on > 0) {
        s_ft.draws++;
        if (dc.n_idx) s_ft.idx_draws++; else if (dc.inl) s_ft.inl_draws++; else s_ft.arr_draws++;
    }
    if (eng_vcache_lookup(layout, allow_remap)) { eng_ft_lap(FT_VCACHE, &ft_t); if (s_ft.on > 0) s_ft.hits++; return; }
    eng_vcache_lend_fill();
    eng_ft_lap(FT_VCACHE, &ft_t);
    if (dc.want_sf && dc_shader_fetch_indexed(layout)) return;
    for (u32 b = 0; b < dc.n_arr && dc.fetch_ok; b++) {
        const u32 first = dc.arr[b].first, count = dc.arr[b].count;
        if (!dc_reserve_refs(count)) { dc.fetch_ok = 0; break; }
        rsx_vertex_ref* out = dc.refs + dc.n_refs;
        for (u32 i = 0; i < count; i++) { out[i].vertex_id = first + i; out[i].base_index = 0; }
        dc.n_refs += count;
    }

    if (dc.n_idx && dc.fetch_ok) {
        const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        const u32 esz = ia.is_u32 ? 4u : 2u;
        const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        const u32 restart_val = rsx_dsp_restart_index(&g.rsx);
        /* The index array's location field is a DMA selector, not the
         * rsx_dsp location enum: 0 selects local memory. */
        const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;

        for (u32 b = 0; b < dc.n_idx && dc.fetch_ok; b++) {
            const u32 first = dc.idx[b].first, count = dc.idx[b].count;
            const u64 start = (u64)ia.offset + (u64)first * esz;
            const u64 bytes = (u64)count * esz;
            const u8* run = NULL;
            if (count && start <= 0xFFFFFFFFull && bytes <= 0xFFFFFFFFull &&
                start + bytes <= 0x100000000ull)
                run = eng_guest_ptr(NULL, ia_loc, (u32)start, (u32)bytes);
            if (run) {
                if (!dc_push_index_run(run, count, ia.is_u32, base_index, restart_en, restart_val))
                    dc.fetch_ok = 0;
                continue;
            }
            for (u32 i = 0; i < count && dc.fetch_ok; i++) {
                const u8* p = run ? run + (size_t)i * esz
                    : eng_guest_ptr(NULL, ia_loc, ia.offset + (first + i) * esz, esz);
                if (!p) { dc.fetch_ok = 0; break; }
                const u32 index = ia.is_u32
                    ? (((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3])
                    : (u32)((p[0] << 8) | p[1]);
                if (restart_en && index == restart_val) {
                    if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts,
                                              dc.n_refs))
                        dc.fetch_ok = 0;
                    continue;
                }
                if (!dc_push_ref(index, base_index)) dc.fetch_ok = 0;
            }
        }
    }
    if (!dc.fetch_ok) return;
    eng_ft_lap(FT_REFS, &ft_t);

    dc.n_source_refs = dc.n_refs;
    if (dc.want_sf && dc_shader_fetch(layout)) {
        eng_ft_lap(FT_SF, &ft_t);
        if (s_ft.on > 0) { s_ft.refs += dc.n_refs; s_ft.span += dc.n_verts; }
        return;
    }
    /* Only a topology this engine rebuilds through an index buffer may share
     * repeated references. A line strip or a point list is drawn in the order
     * it arrived, so collapsing duplicates would reorder it. Array batches in
     * ascending, non-overlapping ranges repeat nothing: the collapse would
     * find no duplicate (11 ms of 211k references in WipEout HD's menu). */
    if (allow_remap && dc.n_refs > 1 && !dc_arrays_unique()) {
        u32 unique = dc.n_refs;
        if (rsx_vertex_remap_build(&dc.ref_remap, dc.refs, dc.n_refs, &unique)) {
            dc.refs_remapped = unique < dc.n_refs;
            dc.n_refs = unique;
        }
    }
    eng_ft_lap(FT_REMAP, &ft_t);
    if (s_ft.on > 0) {
        s_ft.refs += dc.n_source_refs; s_ft.uniq += dc.n_refs; s_ft.attr_verts += (u64)dc.n_refs * layout->count;
        u32 lo = 0xFFFFFFFFu, hi = 0;
        for (u32 i = 0; i < dc.n_refs; i++) { const u32 v = dc.refs[i].vertex_id; if (v < lo) lo = v; if (v > hi) hi = v; }
        if (dc.n_refs) s_ft.span += (u64)hi - lo + 1u;
    }

    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
    rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, dc.inl, dc.inl_bytes);
    if (s_ft.on > 0) ft_t = eng_now_us();
    /* References that are the array batches as they came (ascending and
     * apart, so not collapsed): the stable ranges follow from the batches. */
    if (!dc.inl && !dc.n_idx && dc.n_arr && dc_arrays_unique())
        rsx_vertex_fetch_plan_prepare_runs(&dc.fetch_plan, dc.refs, dc.n_refs, dc.arr, dc.n_arr);
    else
        rsx_vertex_fetch_plan_prepare(&dc.fetch_plan, dc.refs, dc.n_refs);
    eng_ft_lap(FT_PREP, &ft_t);
    const u64 vbytes = (u64)dc.n_refs * layout->stride;
    if (!(s_vc_fill >= 0 && s_vc_lent == s_vc_fill ? eng_vcache_reserve_fill(vbytes)
                                                   : dc_reserve_verts(vbytes))) {
        dc.fetch_ok = 0;
        return;
    }
    eng_ft_lap(FT_RESERVE, &ft_t);
    if (!rsx_vertex_fetch_many(&dc.fetch_plan, dc.refs, dc.n_refs,
                               layout->stride ? dc.verts : NULL)) {
        dc.fetch_ok = 0;
        return;
    }
    dc.n_verts = dc.n_refs;
    eng_ft_lap(FT_DECODE, &ft_t);
    eng_vcache_store();
    eng_ft_lap(FT_STORE, &ft_t);
}

/* TEMP diagnostic. RSX_ENGINE_FETCH_SLOW=<us>: one line for every draw whose
 * fetch took at least <us> microseconds, and for every vertex-cache candidate
 * that did not hit: frame, the draw, its source ranges, the cache's decision,
 * the path taken, and (with RSX_ENGINE_FETCH_STATS=1) the time by stage. */
static void dc_fetch(const rsx_vertex_layout_plan* layout, int allow_remap)
{
    static long thr = -2;
    if (thr == -2) { const char* e = getenv("RSX_ENGINE_FETCH_SLOW"); thr = e && *e ? atol(e) : -1; }
    if (thr < 0) { dc_fetch_body(layout, allow_remap); return; }
    u64 us0[FT_N], pf0[FT_N];
    memcpy(us0, s_ft.us, sizeof us0);
    s_ft_pf_on = 1;
    memcpy(pf0, s_ft_pf, sizeof pf0);
    s_vcd.why = 0;
    const u64 t0 = eng_now_us();
    const u64 f0 = eng_pagefaults();
    s_ft_pf_last = f0;
    dc_fetch_body(layout, allow_remap);
    const u64 dt = eng_now_us() - t0;
    const u64 faults = eng_pagefaults() - f0;
    if ((long)dt < thr && s_vcd.why <= 1) return;
    u32 refs = 0;
    for (u32 b = 0; b < dc.n_arr; b++) refs += dc.arr[b].count;
    for (u32 b = 0; b < dc.n_idx; b++) refs += dc.idx[b].count;
    const char* path = !dc.fetch_ok ? "failed" : dc.n_immediate ? "imm" : s_vcd.why == 1 ? "vc-hit"
                     : dc.shader_fetch ? "sf" : "cpu";
    char buf[1400];
    int k = snprintf(buf, sizeof buf,
        "[fetch-slow] frame %u t %llu us %llu prim %u arr %u idx %u inl %u refs %u verts %u stride %u attrs %u"
        " path %s vc %d/%d key %08x content %08x lo %u hi %u vertsKB %llu sfKB %u base 0x%x |",
        g.frames, (unsigned long long)t0, (unsigned long long)dt, g.rsx.current_primitive, dc.n_arr, dc.n_idx,
        dc.inl_bytes, refs, dc.n_verts, layout->stride, layout->count, path, s_vcd.why, s_vcd.entry,
        (u32)s_vcd.key, (u32)s_vcd.content, s_vcd.lo, s_vcd.hi,
        (unsigned long long)(((u64)dc.n_verts * layout->stride) >> 10),
        dc.shader_fetch ? dc.sf.size >> 10 : 0u, dc.fetch_plan.base_offset);
    for (u32 slot = 0; slot < layout->count && k < (int)sizeof buf; slot++) {
        const u32 a = layout->attrs[slot];
        const rsx_dsp_vertex_attr* d = &dc.fetch_plan.attr[a].desc;
        k += snprintf(buf + k, sizeof buf - (size_t)k, " a%u t%u s%u st%u f%u L%u @0x%08x", a, d->type, d->size,
                      dc.fetch_plan.attr[a].stride, d->frequency, d->location, d->offset);
    }
    if (s_vcd.why && k < (int)sizeof buf) {
        eng_vrange r[RSX_DSP_NUM_VERTEX_ATTR];
        const int n = eng_vcache_ranges(&dc.fetch_plan, s_vcd.lo, s_vcd.hi, r);
        for (int i = 0; i < n && k < (int)sizeof buf; i++)
            k += snprintf(buf + k, sizeof buf - (size_t)k, " | src L%u 0x%08x+%uKB", r[i].loc, r[i].start,
                          (r[i].end - r[i].start) >> 10);
    }
    if (s_ft.on > 0)
        for (int i = 0; i < FT_N && k < (int)sizeof buf; i++)
            if (s_ft.us[i] != us0[i] || s_ft_pf[i] != pf0[i])
                k += snprintf(buf + k, sizeof buf - (size_t)k, " %s %llu/pf%llu", s_ft_name[i],
                              (unsigned long long)(s_ft.us[i] - us0[i]),
                              (unsigned long long)(s_ft_pf[i] - pf0[i]));
    if (k < (int)sizeof buf)
        snprintf(buf + k, sizeof buf - (size_t)k, " | faults %llu", (unsigned long long)faults);
    fprintf(stderr, "%s\n", buf);
}

/* ---- sink ---------------------------------------------------------------- */

static void sink_begin(void* user, const rsx_dispatch* r, u32 prim)
{
    (void)user; (void)prim;
    dc_reset();
    dc.inline_dropped_at_begin = r->inline_dropped;
}

/* A malformed/unbounded group must not render a truncated primitive. */
#define ENG_MAX_IMMEDIATE_VERTICES 4096u
static void sink_immediate_vertex(void* user, const rsx_dispatch* r)
{
    (void)user;
    dc.n_packets++;
    if (!dc.fetch_ok) return;
    if (dc.n_immediate == ENG_MAX_IMMEDIATE_VERTICES) {
        dc.fetch_ok = 0;
        return;
    }
    if (dc.n_immediate == dc.cap_immediate) {
        const u32 next = dc.cap_immediate ? dc.cap_immediate * 2u : 64u;
        void* p = realloc(dc.immediate, (size_t)next * sizeof(*dc.immediate));
        if (!p) { dc.fetch_ok = 0; return; }
        dc.immediate = p;
        dc.cap_immediate = next;
    }
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        float* value = dc.immediate[dc.n_immediate][attr];
        rsx_dsp_vertex_default(r, attr, value);
        /* The legacy default getter treats all-zero words as unwritten.
         * Direct and folded constants may explicitly set W/alpha to zero. */
        const u32 base = (0x1C00u + attr * 16u) >> 2;
        if (r->seen[base] || r->seen[base + 1] ||
            r->seen[base + 2] || r->seen[base + 3])
            memcpy(value, &r->regs[base], 16u);
    }
    dc.n_immediate++;
}

/* Append a (first, count) batch, folded into the previous one when it
 * continues it. The list grows: a title may split one draw into hundreds of
 * packets (WipEout HD's menu particle field is 836 DRAW_ARRAYS of 256), and
 * a batch left out is part of the draw left out. */
static void dc_push_batch(eng_batch** list, u32* n, u32* cap, u32 first, u32 count)
{
    if (*n && (*list)[*n - 1].first + (*list)[*n - 1].count == first &&
        (*list)[*n - 1].count + count >= count) {
        (*list)[*n - 1].count += count;
        return;
    }
    if (*n >= *cap) {
        const u32 next = *cap ? *cap * 2u : ENG_BATCHES_INIT;
        eng_batch* p = (eng_batch*)realloc(*list, (size_t)next * sizeof(*p));
        if (!p) { dc.fetch_ok = 0; return; }
        *list = p;
        *cap = next;
    }
    (*list)[*n].first = first;
    (*list)[*n].count = count;
    (*n)++;
}

static void sink_draw_arrays(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    dc_push_batch(&dc.arr, &dc.n_arr, &dc.cap_arr, first, count);
}

/* INLINE_ARRAY delivers one finished stream rather than a (first, count)
 * range; queue it as an ordinary consecutive batch and let the fetch plan
 * read the vertices out of it (rsx_vertex_fetch_plan_set_inline). */
static void sink_inline_array(void* user, const rsx_dispatch* r,
                              const u8* data, u32 bytes)
{
    (void)user;
    /* Record source presence even when its declaration or length is invalid,
     * so mixed immediate/inline groups cannot draw a partial prefix. */
    dc.inl = data;
    dc.inl_bytes = bytes;
    const u32 stride = rsx_vertex_inline_layout(r, NULL);
    if (!stride || bytes < stride) return;
    dc.n_packets++;
    dc_push_batch(&dc.arr, &dc.n_arr, &dc.cap_arr, 0, bytes / stride);
}

static void sink_draw_index(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    dc_push_batch(&dc.idx, &dc.n_idx, &dc.cap_idx, first, count);
}

/* Which texture units this draw binds, and from where: a unit naming a
 * registered colour surface samples that live target rather than guest
 * memory (every post-process, shadow and reflection in a PS3 title is a
 * render-to-texture read back through a texture unit), a unit naming a
 * tracked zeta in DEPTH24_D8 samples its snapshot, and everything else is a
 * guest upload (rsx_live_draw.c:5986-6062). */
/* A direct copy is valid only for the entire matching physical sample
 * layout. Reinterpreted, swizzled, mipmapped and subrectangle aliases need a
 * different conversion and must not silently sample stale guest bytes. */
static int eng_color_feedback_compatible(const eng_surface* s,
                                          const rsx_dsp_texture* t,
                                          const rsx_dsp_surface* sf)
{
    const u32 base = t->format & 0x9fu;
    u32 bpp = 0, color = 0;
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:        if (base == 0x85u) { bpp = 4; color = 8; } break;
    case RSX_BE_FMT_R16G16B16A16F:   if (base == 0x9au) { bpp = 8; color = 11; } break;
    case RSX_BE_FMT_R32G32B32A32F:   if (base == 0x9bu) { bpp = 16; color = 12; } break;
    case RSX_BE_FMT_R32F:            if (base == 0x9cu) { bpp = 4; color = 13; } break;
    default: break;
    }
    if (!bpp || sf->color_format != color || sf->raster_type != 1 ||
        !(t->format & 0x20u) || t->dimension != 2 ||
        t->cubemap || t->mipmaps > 1 || t->depth > 1 ||
        t->width != s->w || t->height != s->h) return 0;
    const u64 row = (u64)s->w * bpp;
    const u64 sp = s->pitch ? s->pitch : row;
    const u64 tp = t->pitch ? t->pitch : row;
    return row && sp >= row && tp == sp;
}

static u32 eng_color_feedback_failure(u32 unit, const eng_surface* s,
                                       const rsx_dsp_texture* t)
{
    static u32 logs;
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    if (PS3_LOG_FIRST(logs, 8))
        fprintf(stderr, "[rsx engine] rejected colour feedback unit %u: "
                "target %ux%u fmt%u pitch%u, texture %ux%u fmt%02X pitch%u "
                "dim%u levels%u cube%u color%u raster%u\n", unit, s->w, s->h, (u32)s->fmt,
                s->pitch, t->width, t->height, t->format, t->pitch,
                t->dimension, t->mipmaps, t->cubemap, sf.color_format, sf.raster_type);
    return ENG_INVALID;
}

/* The same chain assembled on the GPU (rsx_draw_backend.texture_copy_target):
 * one texture kept on the level-0 surface, its levels copied from the level
 * surfaces again whenever one of them has been drawn to since. 0 when a level
 * has no surface of the texture's format at least the level's size; the
 * caller then goes through guest memory. */
static u32 eng_mip_chain_gpu(const rsx_dsp_texture* t, u32 base)
{
    if (!g.be->texture_copy_target || t->mipmaps > RSX_MAX_TEXTURE_LEVELS) return 0;
    u32 level[RSX_MAX_TEXTURE_LEVELS];
    u32 off = t->offset, w = t->width, h = t->height;
    u64 shape = eng_fnv1a(&t->format, sizeof t->format, 1469598103934665603ull);
    shape = eng_fnv1a(&t->remap, sizeof t->remap, shape);
    shape = eng_fnv1a(&t->width, sizeof t->width, shape);
    shape = eng_fnv1a(&t->height, sizeof t->height, shape);
    shape = eng_fnv1a(&t->mipmaps, sizeof t->mipmaps, shape);
    u64 key = 1469598103934665603ull;
    for (u32 l = 0; l < t->mipmaps; l++) {
        u32 i = 0;
        for (; i < g.n_surfaces; i++) {
            const eng_surface* s = &g.surfaces[i];
            if (s->handle && s->location == t->location && s->offset == off &&
                s->fmt == g.surfaces[base].fmt && s->w >= w && s->h >= h)
                break;
        }
        if (i == g.n_surfaces) return 0;
        level[l] = i;
        key = eng_fnv1a(&g.surfaces[i].handle, sizeof g.surfaces[i].handle, key);
        key = eng_fnv1a(&g.surfaces[i].color_serial, sizeof g.surfaces[i].color_serial, key);
        off += t->pitch * h;
        if (w > 1) w >>= 1;
        if (h > 1) h >>= 1;
    }
    eng_surface* b = &g.surfaces[base];
    if (b->mip_chain && b->mip_shape == shape && b->mip_key == key) return b->mip_chain;
    if (b->mip_chain && b->mip_shape != shape) {
        g.be->texture_release(g.be->user, b->mip_chain);
        b->mip_chain = 0;
    }
    /* Kept while the shape holds: texture_create waits for the GPU. */
    const u32 tex = b->mip_chain ? b->mip_chain
                  : g.be->texture_create(g.be->user, b->fmt, t->width, t->height,
                                         t->mipmaps, 1, t->remap & 0xFFFFu, t->format);
    if (!tex) return 0;
    b->mip_chain = 0;
    w = t->width; h = t->height;
    for (u32 l = 0; l < t->mipmaps; l++) {
        g.surfaces[level[l]].last_use = g.frames;
        if (!g.be->texture_copy_target(g.be->user, tex, l, g.surfaces[level[l]].handle, w, h)) {
            g.be->texture_release(g.be->user, tex);
            return 0;
        }
        if (w > 1) w >>= 1;
        if (h > 1) h >>= 1;
    }
    b->mip_chain = tex;
    b->mip_shape = shape;
    b->mip_key = key;
    return tex;
}

/* A colour target sampled through a texture smaller than the target, on the
 * target's own rows (linear, the same pitch and pixel format, no antialiasing):
 * the texture is the target's top-left t.width x t.height, and that region is
 * what the RSX reads with normalised coordinates. eng_surface_get keeps one
 * target for a smaller clip at the same address, so a title that varies its
 * render width from frame to frame samples a region of a larger target
 * (WipEout HD's 1080p scene, 1920 - 20 * level wide in a 1920-wide target,
 * stretched to the frame by its final pass; sampled whole, the picture showed
 * the scene at 1:1 in its left part and old columns to the right). The region
 * is copied on the GPU into a texture of its own size, kept by (address,
 * shape) and copied again only when the target was written since, as RPCS3
 * makes a temporary subresource copy for it. 0: not such a texture, or no
 * copy could be made (the caller then samples the whole target, as before).
 * Control: -DENG_SUBRECT_WHOLE. */
#define ENG_SUBRECT_MAX 48
static struct { u32 tex, location, offset, last_use; u64 shape, key; } s_sr[ENG_SUBRECT_MAX];
static u32 s_sr_n;

static void eng_subrect_release_all(void)
{
    for (u32 i = 0; i < s_sr_n; i++)
        if (s_sr[i].tex && g.be && g.be->texture_release) g.be->texture_release(g.be->user, s_sr[i].tex);
    memset(s_sr, 0, sizeof s_sr);
    s_sr_n = 0;
}

static u32 eng_subrect_texture(const rsx_dsp_texture* t, u32 slot)
{
#ifdef ENG_SUBRECT_WHOLE
    (void)t; (void)slot;
    return 0;
#else
    const eng_surface* s = &g.surfaces[slot];
    if (t->width >= s->w && t->height >= s->h) return 0;           /* the whole target */
    if (t->width > s->w || t->height > s->h || !t->width || !t->height) return 0;
    if (s->aa_grid && s->aa_grid != (1u | (1u << 8))) return 0;     /* held at sample resolution */
    if (!(t->format & RSX_TEX_FMT_LINEAR) || t->dimension != 2 || t->cubemap || t->mipmaps > 1 ||
        t->depth > 1 || !g.be->texture_create || !g.be->texture_copy_target)
        return 0;
    u32 bpp = 0;
    const u32 base = t->format & RSX_TEX_FMT_BASE_MASK;
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:      if (base == RSX_TEX_FMT_A8R8G8B8) bpp = 4; break;
    case RSX_BE_FMT_R16G16B16A16F: if (base == RSX_TEX_FMT_W16Z16Y16X16_FLOAT) bpp = 8; break;
    case RSX_BE_FMT_R32G32B32A32F: if (base == RSX_TEX_FMT_W32Z32Y32X32_FLOAT) bpp = 16; break;
    case RSX_BE_FMT_R32F:          if (base == RSX_TEX_FMT_X32_FLOAT) bpp = 4; break;
    default: break;
    }
    if (!bpp) return 0;
    const u32 sp = s->pitch ? s->pitch : s->w * bpp, tp = t->pitch ? t->pitch : t->width * bpp;
    if (sp != tp) return 0;                                         /* other rows: not a region */

    u64 shape = eng_fnv1a(&t->format, sizeof t->format, 1469598103934665603ull);
    shape = eng_fnv1a(&t->remap, sizeof t->remap, shape);
    shape = eng_fnv1a(&t->width, sizeof t->width, shape);
    shape = eng_fnv1a(&t->height, sizeof t->height, shape);
    u64 key = eng_fnv1a(&s->handle, sizeof s->handle, 1469598103934665603ull);
    key = eng_fnv1a(&s->color_serial, sizeof s->color_serial, key);
    u32 i = 0;
    for (; i < s_sr_n; i++)
        if (s_sr[i].location == t->location && s_sr[i].offset == t->offset && s_sr[i].shape == shape) break;
    if (i < s_sr_n && s_sr[i].key == key) { s_sr[i].last_use = g.frames; return s_sr[i].tex; }
    if (i == s_sr_n) {
        if (s_sr_n < ENG_SUBRECT_MAX) {
            i = s_sr_n++;
        } else {
            i = 0;                                                  /* the least recently used */
            for (u32 k = 1; k < s_sr_n; k++) if (s_sr[k].last_use < s_sr[i].last_use) i = k;
            if (s_sr[i].tex) g.be->texture_release(g.be->user, s_sr[i].tex);
        }
        memset(&s_sr[i], 0, sizeof s_sr[i]);
        s_sr[i].tex = g.be->texture_create(g.be->user, s->fmt, t->width, t->height, 1, 1,
                                           t->remap & 0xFFFFu, t->format);
        s_sr[i].location = t->location; s_sr[i].offset = t->offset; s_sr[i].shape = shape;
        static u32 logs;
        if (PS3_LOG_FIRST(logs, 8))
            fprintf(stderr, "[rsx engine] texture %u:0x%08X %ux%u samples the top-left of the %ux%u"
                            " target there: a copy of that region\n",
                    t->location, t->offset, t->width, t->height, s->w, s->h);
    }
    s_sr[i].last_use = g.frames;
    s_sr[i].key = 0;
    if (!s_sr[i].tex || !g.be->texture_copy_target(g.be->user, s_sr[i].tex, 0, s->handle,
                                                     t->width, t->height))
        return 0;
    s_sr[i].key = key;
    return s_sr[i].tex;
#endif
}

/* A linear mip chain the title rendered level by level, every level at level
 * 0's pitch: each level found as a colour surface goes to guest memory, so the
 * texture uploads with all its levels. The live surface is level 0 alone
 * (WipEout HD's menu transition renders 640x360 down to 40x22 and samples it
 * NEAREST_MIPMAP_NEAREST). 0 when a level's surface cannot be stored. */
static int eng_mip_chain_to_guest(const rsx_dsp_texture* t)
{
    u32 off = t->offset, h = t->height;
    for (u32 l = 0; l < t->mipmaps && l < RSX_MAX_TEXTURE_LEVELS; l++) {
        for (u32 i = 0; i < g.n_surfaces; i++) {
            if (!g.surfaces[i].handle || g.surfaces[i].location != t->location ||
                g.surfaces[i].offset != off)
                continue;
            if (!eng_surface_to_guest(i, RB_MIPCHAIN)) return 0;
            g.surfaces[i].last_use = g.frames;
            break;
        }
        off += t->pitch * h;
        if (h > 1) h >>= 1;
    }
    return 1;
}

/* Can a colour or depth target be at (location, offset)? A bit per address
 * hash, set for every target and rebuilt when the set changes (g.surf_gen is
 * bumped wherever one is created or replaced): a texture that no target
 * shares an address with skips both scans in sink_bind_textures. Control:
 * ENG_TGT_FILTER_STALE keeps the first set built. */
static u64 s_tgt_bits[64];
static u32 s_tgt_gen;
static int s_tgt_ok;
static u32 eng_tgt_bit(u32 location, u32 offset)
{
    return ((offset >> 12) ^ (offset >> 24) ^ (location << 11)) & 4095u;
}
static int eng_maybe_target(u32 location, u32 offset)
{
#ifdef ENG_TGT_FILTER_STALE
    if (!s_tgt_ok) {
#else
    if (!s_tgt_ok || s_tgt_gen != g.surf_gen) {
#endif
        memset(s_tgt_bits, 0, sizeof s_tgt_bits);
        for (u32 i = 0; i < g.n_surfaces; i++) {
            const u32 b = eng_tgt_bit(g.surfaces[i].location, g.surfaces[i].offset);
            s_tgt_bits[b >> 6] |= 1ull << (b & 63u);
        }
        for (u32 i = 0; i < g.n_zdepths; i++) {
            const u32 b = eng_tgt_bit(g.zdepths[i].location, g.zdepths[i].offset);
            s_tgt_bits[b >> 6] |= 1ull << (b & 63u);
        }
        s_tgt_gen = g.surf_gen;
        s_tgt_ok = 1;
    }
    const u32 b = eng_tgt_bit(location, offset);
    return (int)((s_tgt_bits[b >> 6] >> (b & 63u)) & 1u);
}

static u32 sink_bind_textures(const u32* target_slots, u32 n_targets,
                              u32 current_zslot, u32 tex_used,
                              u32 textures[RSX_BE_MAX_TEXTURES],
                              rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES])
{
    const u32 srgb_units = tex_used >> 16;   /* eng_pipeline_get */
    tex_used &= 0xFFFFu;
    u32 mask = 0;
    u32 feedback[RSX_BE_MAX_COLOR_TARGETS] = {0};
    if (eng_addr_log_on()) for (u32 i = 0; i < 16; i++) {
        rsx_dsp_vertex_attr va;
        rsx_dsp_get_vertex_attr(&g.rsx, i, &va);
        if (va.size) eng_addr_log("vertex", va.location, va.offset, va.stride, va.size, va.type);
    }
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        /* A unit left enabled by an earlier draw but not sampled by this
         * program is skipped: resolving it would cost a cache check, and an
         * aliased surface a store to guest memory, for nothing. */
        if (!((tex_used >> u) & 1u)) continue;
        rsx_dsp_texture t;
        eng_get_tex(u, &t);
        if (!t.enabled) continue;
        eng_addr_log("texture", t.location, t.offset, t.width, t.height, t.format);
        mask |= 1u << u;
        eng_decode_sampler(t.filter, t.wrap, t.control0, &samplers[u]);
        samplers[u].border = eng_border_class(t.format, t.border_color);

        int sampled = -1, own = 0, surface_at = -1;
        /* DXT data is never a render target's output: no surface colour
         * format is block-compressed, so whatever a compressed texture names
         * came from memory. Matching it against a target at the same offset
         * found the current colour target and dropped the draw as an
         * incompatible feedback read (a 16x16 DXT1 texture over a 1280x720
         * target in Resistance: Fall of Man). Neither colour nor depth
         * surfaces are looked up for it. */
        const u32 base_fmt = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
        const int compressed = base_fmt == RSX_TEX_FMT_DXT1 ||
                               base_fmt == RSX_TEX_FMT_DXT23 ||
                               base_fmt == RSX_TEX_FMT_DXT45;
        const int scan = !compressed && eng_maybe_target(t.location, t.offset);
        for (u32 i = 0; i < g.n_surfaces && scan; i++) {
            if (!g.surfaces[i].handle || g.surfaces[i].location != t.location ||
                g.surfaces[i].offset != t.offset || s_wc[i].newer)
                continue;
            surface_at = (int)i;
            g.surfaces[i].last_use = g.frames;
            /* A current attachment requires an ordered immutable copy; it
             * cannot be sampled directly while the host pass writes it. */
            for (u32 k = 0; k < n_targets; k++) if (target_slots[k] == i) own = 1;
            if (own) break;
            sampled = (int)i;
            break;
        }
        /* The depth at this address, when it was written after any colour
         * there: a depth-only pass names its zeta as a colour target too. */
        int zsrc = -1;
        for (u32 i = 0; i < g.n_zdepths && scan; i++) {
            const eng_zdepth* z = &g.zdepths[i];
            if (z->location != t.location || z->offset != t.offset || !z->depth_serial)
                continue;
            if (surface_at < 0 || z->depth_serial > g.surfaces[surface_at].color_serial) {
                zsrc = (int)i;
                g.zdepths[i].last_use = g.frames;
            }
            break;
        }
        if (zsrc >= 0) {
            /* DEPTH24_D8 keeps the backend's own snapshot when it has one;
             * anything else goes through guest memory. */
            eng_texdump_path(t.offset, u, "depth", zsrc);
            if (base_fmt == RSX_TEX_FMT_DEPTH24_D8 && current_zslot != (u32)zsrc) {
                const u32 snap = eng_zdepth_snapshot((u32)zsrc, t.width, t.height);
                if (snap) { textures[u] = snap; continue; }
            }
            const u32 conv = eng_zdepth_as_color((u32)zsrc, &t);
            if (conv) { textures[u] = conv; continue; }
            if (eng_zdepth_to_guest((u32)zsrc)) {
                textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                               t.width, t.height, t.mipmaps, t.pitch,
                                               (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
                continue;
            }
        }
        if (own && zsrc < 0 && g.be->color_snapshot) {
            eng_texdump_path(t.offset, u, "own target", surface_at);
            eng_surface* s = &g.surfaces[surface_at];
            rsx_dsp_surface sf;
            rsx_dsp_get_surface(&g.rsx, &sf);
            if (!eng_color_feedback_compatible(s, &t, &sf))
                return eng_color_feedback_failure(u, s, &t);
            u32 k = 0;
            while (k < n_targets && target_slots[k] != (u32)surface_at) k++;
            if (k == n_targets) return eng_color_feedback_failure(u, s, &t);
            if (!feedback[k]) {
                const u32 copy = g.be->color_snapshot(g.be->user, s->handle);
                if (!copy) return eng_color_feedback_failure(u, s, &t);
                if (s->feedback) g.be->texture_release(g.be->user, s->feedback);
                s->feedback = feedback[k] = copy;
            }
            if (g.be->surface_view) {
                textures[u] = g.be->surface_view(g.be->user, feedback[k],
                                               t.remap & 0xffffu, t.format);
                if (!textures[u]) return eng_color_feedback_failure(u, s, &t);
            } else if ((t.remap & 0xffffu) == 0xaae4u) {
                textures[u] = feedback[k];
            } else {
                return eng_color_feedback_failure(u, s, &t);
            }
            continue;
        }
        if (sampled >= 0 && zsrc < 0 && t.mipmaps > 1 && t.dimension == 2 &&
            !t.cubemap && (t.format & RSX_TEX_FMT_LINEAR) && t.pitch &&
            g.surfaces[sampled].fmt == RSX_BE_FMT_R8G8B8A8 &&
            base_fmt == RSX_TEX_FMT_A8R8G8B8) {
            const u32 chain = eng_mip_chain_gpu(&t, (u32)sampled);
            if (chain) { textures[u] = chain; continue; }
        }
        if (sampled >= 0 && zsrc < 0 && t.mipmaps > 1 && t.dimension == 2 &&
            !t.cubemap && (t.format & RSX_TEX_FMT_LINEAR) && t.pitch &&
            g.surfaces[sampled].fmt == RSX_BE_FMT_R8G8B8A8 &&
            base_fmt == RSX_TEX_FMT_A8R8G8B8 && eng_mip_chain_to_guest(&t)) {
            textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                           t.width, t.height, t.mipmaps, t.pitch,
                                           0, t.remap & 0xFFFFu, 1u);
            continue;
        }
        if (sampled >= 0 && zsrc < 0 &&
            g.surfaces[sampled].fmt == RSX_BE_FMT_R8G8B8A8 &&
            eng_format_reinterprets_rgba8(base_fmt) &&
            eng_surface_to_guest((u32)sampled, RB_REINTERP)) {
            textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                           t.width, t.height, t.mipmaps, t.pitch,
                                           (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
            continue;
        }
        if (sampled >= 0 && eng_texdump_on(t.offset)) {
            const eng_surface* ds = &g.surfaces[sampled];
            static u32 nlog;
            if (nlog++ < 4)
                fprintf(stderr, "[texdump] surface %d: loc %u %ux%u pitch %u fmt %d color_serial %llu"
                                " (now %llu) guest_dirty %d wc locked %d newer %d; texture fmt 0x%02X"
                                " %ux%u pitch %u remap 0x%04X\n", sampled, ds->location, ds->w, ds->h,
                        ds->pitch, (int)ds->fmt, (unsigned long long)ds->color_serial,
                        (unsigned long long)g.write_serial, ds->guest_dirty, s_wc[sampled].locked,
                        s_wc[sampled].newer, t.format & 0xFFu, t.width, t.height, t.pitch,
                        t.remap & 0xFFFFu);
        }
        if (sampled >= 0 && zsrc < 0) {
            const u32 region = eng_subrect_texture(&t, (u32)sampled);
            if (region) {
                eng_texdump_path(t.offset, u, "surface region", sampled);
                textures[u] = region;
                continue;
            }
        }
        if (sampled >= 0) eng_texdump_path(t.offset, u, "surface", sampled);
        if (sampled >= 0) {
            const u32 view = g.be->surface_view
                ? g.be->surface_view(g.be->user, g.surfaces[sampled].handle,
                                     t.remap & 0xFFFFu, t.format)
                : 0;
            textures[u] = view ? view : g.surfaces[sampled].handle;
            continue;
        }
        if (base_fmt == RSX_TEX_FMT_DEPTH24_D8) {
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location &&
                    g.zdepths[i].offset == t.offset && current_zslot != i) {
                    g.zdepths[i].last_use = g.frames;
                    const u32 snap = eng_zdepth_snapshot(i, t.width, t.height);
                    if (snap) textures[u] = snap;
                    break;
                }
            if (textures[u]) continue;
        }
        eng_texdump_path(t.offset, u, "memory", -1);
        textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                       t.width, t.height, t.mipmaps, t.pitch,
                                       (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
    }
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        if (!((srgb_units & mask) >> u & 1u) || !textures[u]) continue;
        const u32 view = g.be->srgb_view(g.be->user, textures[u]);
        if (view) { textures[u] = view; continue; }
        static u32 logs;
        if (PS3_LOG_FIRST(logs, 8))
            fprintf(stderr, "[rsx engine] unit %u: no sRGB view of handle %u, "
                    "sampled without gamma\n", u, textures[u]);
    }
    return mask;
}

static u32 sink_bind_vertex_textures(
    u32 vtex_mask, u32 textures[RSX_BE_MAX_VERTEX_TEXTURES],
    rsx_be_sampler_desc samplers[RSX_BE_MAX_VERTEX_TEXTURES])
{
    u32 bound = 0;
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        if (!((vtex_mask >> u) & 1u)) continue;
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        eng_decode_sampler(vt.filter, vt.wrap, vt.control0, &samplers[u]);
        samplers[u].border = eng_border_class(vt.format, vt.border_color);
        /* A vertex unit has no crossbar, so its remap is the identity. */
        textures[u] = eng_texture_slot(vt.location, vt.offset, vt.format,
                                       vt.width, vt.height, vt.mipmaps,
                                       vt.pitch, 0, 0xAAE4u, 1u);
        if (textures[u]) bound |= 1u << u;
    }
    return bound;
}

/* RSX_ENGINE_SURF_LOG=<n>: every n-th presented frame, one "[surf]" line of the targets that
 * frame's draws went into: each distinct clip (in samples, as the guest declares it), colour
 * and zeta format and antialias mode of SET_SURFACE_FORMAT and the enable, alpha-to-coverage
 * and alpha-to-one bits of ANTI_ALIASING_CONTROL ("ctl", 0x1D7C & 0x111: ctl11, ctl10, ctl01,
 * and ctl1xx with alpha to one), with its draw count. What a video
 * mode or a dynamic resolution makes the guest bind, read off its own commands. Draws
 * RSX_ENGINE_FORCE_MSAA forced are counted apart, tagged "ms<samples>" (as the guest set
 * their control). */
#define ENG_SL_MAX 32
static struct {
    u32 every;              /* 0: off */
    u32 n, dropped;
    struct { u32 w, h, cfmt, zfmt, aa, ctl, ms, draws; } e[ENG_SL_MAX];
} s_sl;

static void eng_sl_note(const rsx_dsp_surface* sf, u32 aa_control, u32 forced)
{
    const u32 ctl = aa_control & 0x111u;
    for (u32 i = 0; i < s_sl.n; i++)
        if (s_sl.e[i].w == sf->clip_w && s_sl.e[i].h == sf->clip_h && s_sl.e[i].cfmt == sf->color_format &&
            s_sl.e[i].zfmt == sf->depth_format && s_sl.e[i].aa == sf->antialias && s_sl.e[i].ctl == ctl &&
            s_sl.e[i].ms == forced) {
            s_sl.e[i].draws++;
            return;
        }
    if (s_sl.n == ENG_SL_MAX) { s_sl.dropped++; return; }
    s_sl.e[s_sl.n].w = sf->clip_w; s_sl.e[s_sl.n].h = sf->clip_h;
    s_sl.e[s_sl.n].cfmt = sf->color_format; s_sl.e[s_sl.n].zfmt = sf->depth_format;
    s_sl.e[s_sl.n].aa = sf->antialias; s_sl.e[s_sl.n].ctl = ctl; s_sl.e[s_sl.n].ms = forced;
    s_sl.e[s_sl.n].draws = 1;
    s_sl.n++;
}

static void eng_sl_emit(void)
{
    if (g.frames % s_sl.every == 0u) {
        char line[2048];
        int k = snprintf(line, sizeof line, "[surf] frame %u:", g.frames);
        for (u32 i = 0; i < s_sl.n && k > 0 && k < (int)sizeof line - 64; i++) {
            char ms[16] = "", ctl[16] = "";
            if (s_sl.e[i].ms) snprintf(ms, sizeof ms, " ms%u", s_sl.e[i].ms);
            if (s_sl.e[i].ctl & 0x100u) snprintf(ctl, sizeof ctl, " ctl%03x", s_sl.e[i].ctl);
            else if (s_sl.e[i].ctl) snprintf(ctl, sizeof ctl, " ctl%02x", s_sl.e[i].ctl);
            k += snprintf(line + k, sizeof line - (size_t)k, " %ux%u c%u z%u aa%u%s%s x%u%s",
                          s_sl.e[i].w, s_sl.e[i].h, s_sl.e[i].cfmt, s_sl.e[i].zfmt, s_sl.e[i].aa,
                          ctl, ms, s_sl.e[i].draws, i + 1 < s_sl.n ? ";" : "");
        }
        fprintf(stderr, "%s%s\n", line, s_sl.dropped ? " (more)" : "");
    }
    s_sl.n = 0;
    s_sl.dropped = 0;
}

/* ---- per-pass capture (diagnostic) --------------------------------------- */

/* RSX_ENGINE_PASS_DUMP=<existing dir>: capture the draws pass by pass, from
 * the first draw RSX_ENGINE_PASS_DUMP_AFTER seconds after the engine's first
 * one, from the first draw whose vertex constant c[N].x is within 0.001 of V
 * with RSX_ENGINE_PASS_DUMP_CONST=N,V (a frame matching an RPCS3 capture's,
 * work/tools/vpconst_cmp.py; N,V,K: at the start of the K-th run of
 * consecutive frames that have such a draw, for a value that recurs: the
 * constant stays set into the next frame's draws before its upload), or, without either, from the frame after the
 * first presented frame of at least RSX_ENGINE_PASS_DUMP_MINDRAWS guest draws
 * (default 1), or, with RSX_ENGINE_PASS_DUMP_FILE=<path>, from the first present
 * after that file exists.
 *
 * A pass is a run of draws and clears into one target set and zeta. When the
 * set changes, each colour target of the pass that ended is read back to
 * <dir>/passNNN_tK.ppm, its zeta to <dir>/passNNN_z.pgm (stretched from its
 * smallest to its largest value), and <dir>/passes.txt gets one line: the
 * targets, the zeta and its depth range, the draw and clear counts, each
 * clear's scissor, and the first draw's state and textures. Each texture
 * names the colour surface (S) and the depth target (Z) at its address with
 * the serial of their last write -- the newer one is what was sampled -- or G
 * for guest memory. Each presented surface goes to <dir>/presentNNN.ppm,
 * named after the pass count, and the capture runs on across presents until
 * RSX_ENGINE_PASS_DUMP_MAX passes (default 64). RSX_ENGINE_PASS_DUMP_DRAWS=1
 * also writes one line per draw to <dir>/draws.txt: its pipeline, colour
 * mask, blend, depth state, fetched vertices (nv) and source references (nr),
 * ANTI_ALIASING_CONTROL (aa), the cull state (enable, CULL_FACE, FRONT_FACE)
 * and the textures it samples (r: the remap).
 *
 * RSX_ENGINE_PASS_DUMP_SHOT=<mask>,<value>[,<fp hash>...] (up to 8 hashes,
 * hex): a draw whose ANTI_ALIASING_CONTROL & mask is value and, when hashes
 * are given, whose fragment program (draws.txt's fp) is one of them, has its
 * colour targets read back just before and just after it:
 * <dir>/passNNN_dDDDD_pre_tK.ppm and _post_tK.ppm, the draw's own effect on
 * the target and nothing else; the index and stderr get a "shot" line. The
 * capture then starts at the first such draw (from _AFTER seconds on, if
 * given), not at a frame; at most 16 draws are shot.
 *
 * The question it answers is which pass of a multi-pass frame first comes out
 * wrong. */
static struct {
    int state;              /* 0 unread, 1 waiting, 2 capturing, 3 done/off */
    const char* dir;
    u32 min_draws;
    u32 after_s;
    u32 max_passes;
    u32 const_c;            /* RSX_ENGINE_PASS_DUMP_CONST: constant, or ~0 */
    float const_v;
    u32 const_k;            /* matching frames to skip (K - 1) */
    u32 const_frame;        /* last matching frame, + 1 (0: none yet) */
    time_t start;
    FILE* index;
    FILE* draws_log;        /* RSX_ENGINE_PASS_DUMP_DRAWS: one line a draw */
    u32 pass;
    int open;
    u32 n_targets, targets[RSX_BE_MAX_COLOR_TARGETS], zslot;
    u32 draws, clears;
    char first[2048];
    int shot_on;            /* RSX_ENGINE_PASS_DUMP_SHOT */
    u32 shot_mask, shot_val, n_shot_fp, shots;
    u64 shot_fp[8];
    int shot_this;          /* the draw in progress is shot */
    u32 shot_pass, shot_draw, shot_ctl;
    const char* trigger;    /* RSX_ENGINE_PASS_DUMP_FILE: arm once this file exists */
} s_pd;
#define PD_MAX_SHOTS 16u

static int pd_open_index(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/passes.txt", s_pd.dir);
    s_pd.index = fopen(path, "w");
    if (!s_pd.index) { s_pd.state = 3; return 0; }
    if (getenv("RSX_ENGINE_PASS_DUMP_DRAWS")) {
        snprintf(path, sizeof path, "%s/draws.txt", s_pd.dir);
        s_pd.draws_log = fopen(path, "w");
    }
    s_pd.state = 2;
    s_pd.open = 0;
    return 1;
}

static int pd_capturing(void)
{
    if (s_pd.state == 0) {
        s_pd.dir = getenv("RSX_ENGINE_PASS_DUMP");
        const char* m = getenv("RSX_ENGINE_PASS_DUMP_MINDRAWS");
        s_pd.min_draws = m ? (u32)strtoul(m, NULL, 0) : 1u;
        const char* a = getenv("RSX_ENGINE_PASS_DUMP_AFTER");
        s_pd.after_s = a ? (u32)strtoul(a, NULL, 0) : 0u;
        const char* x = getenv("RSX_ENGINE_PASS_DUMP_MAX");
        s_pd.max_passes = x ? (u32)strtoul(x, NULL, 0) : 64u;
        const char* k = getenv("RSX_ENGINE_PASS_DUMP_CONST");
        s_pd.const_c = ~0u;
        u32 nth = 1;
        if (k && (sscanf(k, "%u,%f,%u", &s_pd.const_c, &s_pd.const_v, &nth) < 2 ||
                  s_pd.const_c >= RSX_DSP_NUM_CONSTANTS || nth == 0))
            s_pd.const_c = ~0u;
        s_pd.const_k = nth - 1;
        const char* tf = getenv("RSX_ENGINE_PASS_DUMP_FILE");   /* <path>: arm at the first present after the file exists (a script beside a played run starts the capture on a screen) */
        s_pd.trigger = (tf && *tf) ? tf : NULL;
        const char* sh = getenv("RSX_ENGINE_PASS_DUMP_SHOT");
        if (sh && *sh) {
            char* e = NULL;
            s_pd.shot_mask = (u32)strtoul(sh, &e, 0);
            if (e && *e == ',') s_pd.shot_val = (u32)strtoul(e + 1, &e, 0);
            while (e && *e == ',' && s_pd.n_shot_fp < 8u)
                s_pd.shot_fp[s_pd.n_shot_fp++] = (u64)strtoull(e + 1, &e, 16);
            s_pd.shot_on = 1;
        }
        s_pd.start = time(NULL);
        s_pd.state = (s_pd.dir && *s_pd.dir) ? 1 : 3;
    }
    /* With both _AFTER and _CONST, the constant is looked for from _AFTER on;
     * with _SHOT, the shot draw. */
    const int after_due = s_pd.after_s && difftime(time(NULL), s_pd.start) >= (double)s_pd.after_s;
    if (s_pd.state == 1 && after_due && s_pd.const_c == ~0u && !s_pd.shot_on && pd_open_index())
        fprintf(s_pd.index, "from a draw of frame %u, %u s in\n", g.frames, s_pd.after_s);
    if (s_pd.state == 1 && s_pd.const_c != ~0u && (!s_pd.after_s || after_due)) {
        float x;
        memcpy(&x, &g.rsx.constants[s_pd.const_c][0], sizeof x);
        const int hit = x - s_pd.const_v < 1e-3f && s_pd.const_v - x < 1e-3f;
        const int fresh = hit && s_pd.const_frame != g.frames + 1 &&
                          (!s_pd.const_frame || s_pd.const_frame != g.frames);
        if (hit) s_pd.const_frame = g.frames + 1;
        if (fresh && s_pd.const_k)
            s_pd.const_k--;
        else if (fresh && pd_open_index())
            fprintf(s_pd.index, "from a draw of frame %u with c[%u].x = %g\n", g.frames,
                    s_pd.const_c, x);
    }
    return s_pd.state == 2;
}

static float pd_half(u16 h)
{
    const u32 e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    float v;
    if (e == 0)       v = (float)m / 16777216.0f;              /* m * 2^-24 */
    else if (e == 31) v = m ? 0.0f : 65504.0f;
    else {
        v = (1.0f + (float)m / 1024.0f);
        for (u32 i = e; i > 15; i--) v *= 2.0f;
        for (u32 i = e; i < 15; i++) v *= 0.5f;
    }
    return (h & 0x8000u) ? -v : v;
}

static u8 pd_unit(float v)
{
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (u8)(v * 255.0f + 0.5f);
}

/* One colour surface to a binary PPM, alpha dropped, floats clamped to [0,1]. */
static void pd_write_surface(u32 slot, const char* path)
{
    const eng_surface* s = &g.surfaces[slot];
    u32 bpp;
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:      bpp = 4;  break;
    case RSX_BE_FMT_R16G16B16A16F: bpp = 8;  break;
    case RSX_BE_FMT_R32G32B32A32F: bpp = 16; break;
    case RSX_BE_FMT_R32F:          bpp = 4;  break;
    default: return;
    }
    if (!s->handle || !s->w || !s->h || !g.be->readback) return;
    u8* raw = (u8*)malloc((size_t)s->w * s->h * bpp);
    u8* rgb = (u8*)malloc((size_t)s->w * s->h * 3u);
    FILE* f = (raw && rgb) ? fopen(path, "wb") : NULL;
    if (f) {
        memset(raw, 0, (size_t)s->w * s->h * bpp);
        eng_sync_guest();
        g.be->readback(g.be->user, s->handle, 0, 0, s->w, s->h, raw, s->w * bpp);
        eng_fs_readback((u64)s->w * s->h * bpp);
        for (size_t i = 0; i < (size_t)s->w * s->h; i++) {
            const u8* p = raw + i * bpp;
            u8* o = rgb + i * 3u;
            if (s->fmt == RSX_BE_FMT_R8G8B8A8) {
                o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
            } else if (s->fmt == RSX_BE_FMT_R16G16B16A16F) {
                for (u32 c = 0; c < 3; c++) {
                    u16 h; memcpy(&h, p + c * 2u, 2);
                    o[c] = pd_unit(pd_half(h));
                }
            } else if (s->fmt == RSX_BE_FMT_R32G32B32A32F) {
                for (u32 c = 0; c < 3; c++) {
                    float v; memcpy(&v, p + c * 4u, 4);
                    o[c] = pd_unit(v);
                }
            } else {
                float v; memcpy(&v, p, 4);
                o[0] = o[1] = o[2] = pd_unit(v);
            }
        }
        fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
        fwrite(rgb, 1, (size_t)s->w * s->h * 3u, f);
        fclose(f);
    }
    free(raw);
    free(rgb);
}

/* A depth target to a greyscale PPM, stretched from its smallest to its
 * largest value so a shallow range still shows; the range goes to the index. */
static void pd_write_depth(u32 zslot, const char* path, float* lo_out, float* hi_out)
{
    const eng_zdepth* z = &g.zdepths[zslot];
    *lo_out = *hi_out = -1.0f;
    if (!g.be->depth_readback || !z->handle) return;
    const u32 w = z->used_w && z->used_w < z->w ? z->used_w : z->w;
    const u32 h = z->used_h && z->used_h < z->h ? z->used_h : z->h;
    float* d = (float*)malloc((size_t)w * h * sizeof(float));
    u8* px = (u8*)malloc((size_t)w * h);
    FILE* f = (d && px) ? fopen(path, "wb") : NULL;
    if (f) {
        eng_sync_guest();
        eng_fs_readback((u64)w * h * 4u);
        if (g.be->depth_readback(g.be->user, z->handle, 0, 0, w, h, d, w * 4u) == 0) {
            float lo = 1.0f, hi = 0.0f;
            for (size_t i = 0; i < (size_t)w * h; i++) {
                if (d[i] < lo) lo = d[i];
                if (d[i] > hi) hi = d[i];
            }
            const float span = hi > lo ? hi - lo : 1.0f;
            for (size_t i = 0; i < (size_t)w * h; i++)
                px[i] = (u8)((d[i] - lo) / span * 255.0f);
            fprintf(f, "P5\n%u %u\n255\n", w, h);
            fwrite(px, 1, (size_t)w * h, f);
            *lo_out = lo; *hi_out = hi;
        }
        fclose(f);
    }
    free(d);
    free(px);
}

static void pd_close_pass(void)
{
    if (!s_pd.open) return;
    char path[1024];
    fprintf(s_pd.index, "pass %03u: draws %u clears %u |", s_pd.pass, s_pd.draws,
            s_pd.clears);
    for (u32 k = 0; k < s_pd.n_targets; k++) {
        const eng_surface* s = &g.surfaces[s_pd.targets[k]];
        fprintf(s_pd.index, " %c 0x%08X fmt %d %ux%u p%u", 'A' + (int)k, s->offset,
                (int)s->fmt, s->w, s->h, s->pitch);
        snprintf(path, sizeof path, "%s/pass%03u_t%u.ppm", s_pd.dir, s_pd.pass, k);
        pd_write_surface(s_pd.targets[k], path);
    }
    if (s_pd.zslot != ENG_INVALID) {
        float lo, hi;
        snprintf(path, sizeof path, "%s/pass%03u_z.pgm", s_pd.dir, s_pd.pass);
        pd_write_depth(s_pd.zslot, path, &lo, &hi);
        const eng_zdepth* z = &g.zdepths[s_pd.zslot];
        fprintf(s_pd.index, " | zeta 0x%08X p%u depth %.9g..%.9g (%ux%u, written %ux%u)",
                z->offset, z->pitch, lo, hi, z->w, z->h, z->used_w, z->used_h);
    }
    fprintf(s_pd.index, " |%s\n", s_pd.first);
    fflush(s_pd.index);
    s_pd.pass++;
    s_pd.open = 0;
    if (s_pd.pass >= s_pd.max_passes) {
        fprintf(s_pd.index, "stopped after %u passes\n", s_pd.pass);
        fclose(s_pd.index);
        s_pd.index = NULL;
        if (s_pd.draws_log) { fclose(s_pd.draws_log); s_pd.draws_log = NULL; }
        s_pd.state = 3;
        fprintf(stderr, "[rsx engine] pass dump: %u passes written to %s\n",
                s_pd.pass, s_pd.dir);
    }
}

/* PS3RECOMP_ENG_POLY_OFFSET=0: draw without the guest's polygon offset (the
 * behaviour before it was honoured). */
static int eng_poly_offset_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET");
        on = !(e && *e && atoi(e) == 0);
    }
    return on;
}

/* The draw's fragment program (eng_fp_debug_hash), for draws.txt: the value
 * RSX_ENGINE_SKIP_FP and the other per-program knobs take. */
static u64 s_pd_fp_hash;
/* The draw's fetched vertex count and source references (indices or array elements, before a
 * topology rebuild), for draws.txt. */
static u32 s_pd_nverts, s_pd_nrefs;

/* RSX_ENGINE_PASS_DUMP_SHOT: the draw in progress is one to shoot. */
static int pd_shot_match(void)
{
    if (!s_pd.shot_on || s_pd.shots >= PD_MAX_SHOTS) return 0;
    if ((rsx_dsp_reg(&g.rsx, M_ANTI_ALIASING_CONTROL) & s_pd.shot_mask) != s_pd.shot_val) return 0;
    if (!s_pd.n_shot_fp) return 1;
    for (u32 i = 0; i < s_pd.n_shot_fp; i++)
        if (s_pd.shot_fp[i] == s_pd_fp_hash) return 1;
    return 0;
}

/* A draw (or, with rs NULL, a clear) into this target set: close the pass
 * when the set changed, and describe the first draw of a new one. */
static void pd_note(const u32* targets, u32 n_targets, u32 zslot,
                    const rsx_be_render_state* rs, u32 pipeline, u32 tex_mask)
{
    /* With RSX_ENGINE_TEXDUMP too, the dump also starts at the first draw
     * into that texture's address. */
    if (!pd_capturing() && s_pd.state == 1 && n_targets &&
        eng_texdump_on(g.surfaces[targets[0]].offset) && pd_open_index())
        fprintf(s_pd.index, "from a draw of frame %u into the RSX_ENGINE_TEXDUMP target\n",
                g.frames);
    /* With _SHOT, at the first draw to shoot. */
    if (!pd_capturing() && s_pd.state == 1 && rs && s_pd.const_c == ~0u &&
        (!s_pd.after_s || difftime(time(NULL), s_pd.start) >= (double)s_pd.after_s) &&
        pd_shot_match() && pd_open_index())
        fprintf(s_pd.index, "from a draw of frame %u (RSX_ENGINE_PASS_DUMP_SHOT)\n", g.frames);
    s_pd.shot_this = 0;
    if (!pd_capturing()) return;
    int same = s_pd.open && s_pd.n_targets == n_targets && s_pd.zslot == zslot;
    for (u32 k = 0; same && k < n_targets; k++) same = s_pd.targets[k] == targets[k];
    if (!same) {
        pd_close_pass();
        s_pd.open = 1;
        s_pd.n_targets = n_targets;
        memcpy(s_pd.targets, targets, n_targets * sizeof(u32));
        s_pd.zslot = zslot;
        s_pd.draws = s_pd.clears = 0;
        s_pd.first[0] = 0;
    }
    if (!rs) {
        s_pd.clears++;
        const u32 h = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
        const u32 v = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
        const size_t n = strlen(s_pd.first);
        snprintf(s_pd.first + n, sizeof s_pd.first - n,
                 " [clear after %u draws, scissor %u,%u %ux%u]",
                 s_pd.draws, h & 0xFFFFu, v & 0xFFFFu, h >> 16, v >> 16);
        return;
    }
    if (s_pd.draws_log) {
        rsx_dsp_index_array ia = { 0, 0, 0 };
        if (dc.n_idx) rsx_dsp_get_index_array(&g.rsx, &ia);
        fprintf(s_pd.draws_log, "pass %03u draw %u: pipe %u fp %016llx cmask %08X blend %u %X/%X"
                " dt %u dw %u at %u nv %u nr %u ia %u:%08X aa %08X cull %u %04X %04X |", s_pd.pass, s_pd.draws, pipeline,
                (unsigned long long)s_pd_fp_hash, rs->color_mask,
                rs->blend_enable, rs->sf_rgb, rs->df_rgb, rs->depth_test, rs->depth_write,
                rs->alpha_test_enable, s_pd_nverts, s_pd_nrefs, dc.n_idx ? (ia.location ? 1u : 0u) : 9u,
                dc.n_idx ? ia.offset : 0u, rsx_dsp_reg(&g.rsx, M_ANTI_ALIASING_CONTROL),
                rs->cull_enable, rs->cull_face & 0xFFFFu, rs->front_face & 0xFFFFu);
        if (rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FILL) & 1u) {
            const u32 f = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FACTOR);
            const u32 b = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
            float ff, fb;
            memcpy(&ff, &f, sizeof ff);
            memcpy(&fb, &b, sizeof fb);
            fprintf(s_pd.draws_log, " po %g/%g", ff, fb);
        }
        for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
            if (!(tex_mask & (1u << u))) continue;
            rsx_dsp_texture t;
            rsx_dsp_get_texture(&g.rsx, u, &t);
            fprintf(s_pd.draws_log, " t%u %u:0x%08X f%02X %ux%u m%u filt%08X c0 %08X r%04X", u,
                    t.location, t.offset, t.format & 0xFFu, t.width, t.height, t.mipmaps,
                    t.filter, t.control0, t.remap & 0xFFFFu);
        }
        for (u32 k = 0; k < g.fp_constants.count; k++) {
            float c[4];
            memcpy(c, g.fp_constants.values[k], sizeof c);
            fprintf(s_pd.draws_log, " fc%u (%g %g %g %g)", k, c[0], c[1], c[2], c[3]);
        }
        /* RSX_ENGINE_PASS_DUMP_VC=<a>-<b>[,<a>-<b>...]: those transform constants too. */
        for (const char* vc = getenv("RSX_ENGINE_PASS_DUMP_VC"); vc && *vc; ) {
            char* e = NULL;
            u32 a = (u32)strtoul(vc, &e, 0), b = a;
            if (e && *e == '-') b = (u32)strtoul(e + 1, &e, 0);
            for (u32 c = a; c <= b && c < RSX_DSP_NUM_CONSTANTS; c++) {
                float f[4];
                memcpy(f, g.rsx.constants[c], sizeof f);
                fprintf(s_pd.draws_log, " vc%u (%.9g %.9g %.9g %.9g)", c, f[0], f[1], f[2], f[3]);
            }
            vc = (e && *e == ',') ? e + 1 : NULL;
        }
        fprintf(s_pd.draws_log, "\n");
    }
    if (pd_shot_match()) {
        s_pd.shot_this = 1;
        s_pd.shot_pass = s_pd.pass;
        s_pd.shot_draw = s_pd.draws;
        s_pd.shot_ctl = rsx_dsp_reg(&g.rsx, M_ANTI_ALIASING_CONTROL);
    }
    if (s_pd.draws++) return;

    rsx_dsp_surface sf;
    rsx_dsp_viewport vp;
    rsx_dsp_get_surface(&g.rsx, &sf);
    rsx_dsp_get_viewport(&g.rsx, &vp);
    size_t at = strlen(s_pd.first);
    at += (size_t)snprintf(s_pd.first + at, sizeof s_pd.first - at,
        " rt_sel %u cfmt %u zfmt %u clip %ux%u | pipe %u dt %u dw %u df %u cmask %08X"
        " blend %u %X/%X stencil %u vpz %g+%g |",
        sf.color_target, sf.color_format, sf.depth_format, sf.clip_w, sf.clip_h,
        pipeline, rs->depth_test, rs->depth_write, rs->depth_func, rs->color_mask,
        rs->blend_enable, rs->sf_rgb, rs->df_rgb, rs->stencil_enable,
        vp.scale[2], vp.translate[2]);
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES && at < sizeof s_pd.first; u++) {
        if (!(tex_mask & (1u << u))) continue;
        rsx_dsp_texture t;
        rsx_dsp_get_texture(&g.rsx, u, &t);
        /* S<n> a colour surface, Z<n> a depth target, each with the serial
         * of its last write: the newer one is what the binding sampled. */
        char src[48] = "G";
        size_t sl = 0;
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == t.location &&
                g.surfaces[i].offset == t.offset) {
                sl = (size_t)snprintf(src, sizeof src, "S%u@%llu", i,
                                      (unsigned long long)g.surfaces[i].color_serial);
                break;
            }
        for (u32 i = 0; i < g.n_zdepths; i++)
            if (g.zdepths[i].location == t.location && g.zdepths[i].offset == t.offset) {
                snprintf(src + sl, sizeof src - sl, "%sZ%u@%llu", sl ? "," : "", i,
                         (unsigned long long)g.zdepths[i].depth_serial);
                break;
            }
        at += (size_t)snprintf(s_pd.first + at, sizeof s_pd.first - at,
            " t%u %u:0x%08X f%02X %ux%u p%u%s r%04X zf%u %s", u, t.location, t.offset,
            t.format & 0xFFu, t.width, t.height, t.pitch, t.cubemap ? " cube" : "",
            t.remap & 0xFFFFu, t.wrap >> 28, src);
    }
}

/* RSX_ENGINE_PASS_DUMP_SHOT: the shot draw's colour targets, before (post 0)
 * and after (post 1) the backend's draw. */
static void pd_shot(const u32* targets, u32 n_targets, int post)
{
    if (!s_pd.shot_this || s_pd.state != 2) return;
    char path[1024];
    for (u32 k = 0; k < n_targets; k++) {
        snprintf(path, sizeof path, "%s/pass%03u_d%04u_%s_t%u.ppm", s_pd.dir, s_pd.shot_pass,
                 s_pd.shot_draw, post ? "post" : "pre", k);
        pd_write_surface(targets[k], path);
    }
    if (!post) return;
    fprintf(s_pd.index, "shot pass %03u draw %u: fp %016llx aa control 0x%08X frame %u\n",
            s_pd.shot_pass, s_pd.shot_draw, (unsigned long long)s_pd_fp_hash, s_pd.shot_ctl,
            g.frames);
    fflush(s_pd.index);
    fprintf(stderr, "[rsx engine] pass dump shot: pass %u draw %u fp %016llx aa control 0x%08X\n",
            s_pd.shot_pass, s_pd.shot_draw, (unsigned long long)s_pd_fp_hash, s_pd.shot_ctl);
    s_pd.shot_this = 0;
    s_pd.shots++;
}

/* RSX_ENGINE_PASS_DUMP_INJECT=<pass>:<hex offset>:<file>[;...]: before the
 * first draw of dump pass <pass>, the colour target at <offset> gets <file>:
 * guest A8R8G8B8 rows at the target's pitch (an RPCS3 capture's memory block,
 * say). The passes after it then run on the reference's input, so they can be
 * compared one to one where an animation phase or history differs. Each entry
 * applies once. */
static void pd_inject(const u32* targets, u32 n_targets)
{
    static const char* spec = (const char*)1;
    static u32 done;
    if (spec == (const char*)1) spec = getenv("RSX_ENGINE_PASS_DUMP_INJECT");
    if (!spec || !*spec || !pd_capturing()) return;
    int same = s_pd.open && s_pd.n_targets == n_targets;
    for (u32 k = 0; same && k < n_targets; k++) same = s_pd.targets[k] == targets[k];
    if (same) return;
    const u32 pass = s_pd.open ? s_pd.pass + 1 : s_pd.pass;
    const char* p = spec;
    for (u32 e = 0; *p && e < 32; e++) {
        unsigned pn = 0, off = 0;
        char path[512];
        int used = 0;
        if (sscanf(p, "%u:%x:%511[^;]%n", &pn, &off, path, &used) != 3) return;
        p += used;
        if (*p == ';') p++;
        if (pn != pass || (done & (1u << e))) continue;
        done |= 1u << e;
        u32 slot = ENG_INVALID;
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].offset == off) { slot = i; break; }
        FILE* f = fopen(path, "rb");
        if (slot == ENG_INVALID || !f || !g.be->color_target_write ||
            g.surfaces[slot].fmt != RSX_BE_FMT_R8G8B8A8) {
            fprintf(stderr, "[rsx engine] pass dump inject 0x%08X at pass %u: %s\n", off, pass,
                    !f ? "cannot open the file" : "no A8R8G8B8 target there");
            if (f) fclose(f);
            continue;
        }
        eng_surface* s = &g.surfaces[slot];
        const u32 pitch = s->pitch ? s->pitch : s->w * 4u;
        u8* src = (u8*)malloc((size_t)pitch * s->h);
        u8* rows = eng_coherence_buffer(s->w * 4u * s->h);
        const size_t got = src ? fread(src, 1, (size_t)pitch * s->h, f) : 0;
        fclose(f);
        if (rows && got == (size_t)pitch * s->h) {
            const int rgba = rsx_texture_argb_is_rgba();
            for (u32 r = 0; r < s->h; r++)
                eng_row_convert(rows + (size_t)r * s->w * 4u, src + (size_t)r * pitch, s->w, rgba, 0);
            g.be->color_target_write(g.be->user, s->handle, 0, 0, s->w, s->h, rows, s->w * 4u);
            s->color_serial = ++g.write_serial;
            fprintf(stderr, "[rsx engine] pass dump inject 0x%08X %ux%u at pass %u from %s\n",
                    off, s->w, s->h, pass, path);
        } else {
            fprintf(stderr, "[rsx engine] pass dump inject 0x%08X at pass %u: %s is short\n",
                    off, pass, path);
        }
        free(src);
    }
}

/* Called on every present: arm on the first frame heavy enough when no delay
 * was asked for, and while capturing, close the pass in progress and write
 * the presented surface. */
static void pd_present(u32 presented)
{
    if (s_pd.state == 0) pd_capturing();
    /* RSX_ENGINE_PASS_DUMP_FILE=<path>: arm at the first present after <path> exists, so a
     * driver outside the process (a PAD_FILE script) starts the capture on the screen it
     * reached. Looked for once a present while waiting. */
    if (s_pd.state == 1 && s_pd.trigger) {
        FILE* t = fopen(s_pd.trigger, "rb");
        if (t) {
            fclose(t);
            if (pd_open_index())
                fprintf(s_pd.index, "frame %u (after %s appeared)\n", g.frames + 1, s_pd.trigger);
        }
        return;
    }
    if (s_pd.state == 1 && !s_pd.after_s && s_pd.const_c == ~0u && !s_pd.shot_on &&
        g.guest_draws >= s_pd.min_draws) {
        if (pd_open_index())
            fprintf(s_pd.index, "frame %u (after a frame of %u guest draws)\n",
                    g.frames + 1, g.guest_draws);
        return;
    }
    if (s_pd.state == 2) {
        char path[1024];
        pd_close_pass();
        if (s_pd.state != 2) return;               /* that pass was the last */
        snprintf(path, sizeof path, "%s/present%03u.ppm", s_pd.dir, s_pd.pass);
        pd_write_surface(presented, path);
        fprintf(s_pd.index, "present%03u: surface %u 0x%08X, %u guest draws\n",
                s_pd.pass, presented, g.surfaces[presented].offset, g.guest_draws);
        fflush(s_pd.index);
    }
}

/* The guest scissor intersected with a w x h target, as out[x, y, w, h] in
 * the target's sample grid. The nv40 reset is a full 4096x4096 window and a
 * never-written register reads 0 here, which the w == 0 test treats as no
 * scissor, so only a real game scissor narrows anything
 * (rsx_live_draw.c:6180-6197). */
static void eng_scissor_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4])
{
    u32 sx = 0, sy = 0, sw = w, sh = h;
    const u32 hr = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
    const u32 vr = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
    /* The scissor is in pixels: scale it to the sample grid. */
    const u32 gx = (hr & 0xFFFFu) * sf->aa_sx, gw = (hr >> 16) * sf->aa_sx;
    const u32 gy = (vr & 0xFFFFu) * sf->aa_sy, gh = (vr >> 16) * sf->aa_sy;
    if (gw > 0 && gh > 0) {
        u32 right = sx + sw, bottom = sy + sh;
        if (gx > sx) sx = gx;
        if (gy > sy) sy = gy;
        if (gx + gw < right)  right = gx + gw;
        if (gy + gh < bottom) bottom = gy + gh;
        sw = right > sx ? right - sx : 0;
        sh = bottom > sy ? bottom - sy : 0;
    }
    out[0] = sx; out[1] = sy; out[2] = sw; out[3] = sh;
}

/* What a CLEAR_SURFACE may write in a w x h target: the surface clip from
 * the origin, then the scissor, as for a draw. Returns 0 when nothing is
 * left, 1 for the whole target, 2 for part of it (out[] the rectangle).
 *
 * Resistance: Fall of Man's co-op split screen renders both views into one
 * 2x1 antialiased 1280x720 scene target: the scissor on the left half (0,0
 * 640x720), a colour and depth clear and player 1's view, then the scissor
 * on the right half (640,0 640x720), a clear and player 2's view. Cleared
 * whole, the second clear wiped player 1's view, and only the HUD, drawn
 * later into the display buffer, was left on that side. */
static int eng_clear_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4])
{
    const u32 cw = sf->clip_w && sf->clip_w < w ? sf->clip_w : w;
    const u32 ch = sf->clip_h && sf->clip_h < h ? sf->clip_h : h;
    eng_scissor_rect(sf, cw, ch, out);
    if (!out[2] || !out[3]) return 0;
    /* Only a scissor narrower than the clip makes a clear partial. A clip
     * smaller than the target alone (a 1280x720 composite pass clearing the
     * 2560x720 zeta of a 2x1 antialiased scene, every frame) stays a whole
     * clear as before: as a partial one it cost every frame a pass of its
     * own, and Resistance's campaign fell from ~30 fps to ~1. */
    const int whole = out[0] == 0 && out[1] == 0 && out[2] >= cw && out[3] >= ch;
    if (whole) { out[0] = out[1] = 0; out[2] = w; out[3] = h; return 1; }
    /* PS3RECOMP_ENG_RECT_CLEAR=0: every clear whole, as before. */
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_RECT_CLEAR"); on = !(e && *e && atoi(e) == 0); }
    if (!on) { out[0] = out[1] = 0; out[2] = w; out[3] = h; return 1; }
    return 2;
}

static void eng_log_rect_clear(const char* what, const u32 rc[4], u32 w, u32 h)
{
    static u32 logs = 0;
    if (PS3_LOG_FIRST(logs, 8))
        fprintf(stderr, "[rsx engine] %s clear limited to %u,%u %ux%u of a %ux%u target\n",
                what, rc[0], rc[1], rc[2], rc[3], w, h);
}

#define SE_DROP(k) do { static int _c = 0; if (g.frames > 2000 && _c < 40) { _c++; \
    rsx_dsp_surface _sf; rsx_dsp_get_surface(&g.rsx, &_sf); \
    fprintf(stderr, "[se-drop] %d frame %u prim %u rt 0x%08X pk %u imm %u arr %u ok %d nv %u\n", k, g.frames, \
        g.rsx.current_primitive, _sf.color_offset[0], dc.n_packets, dc.n_immediate, dc.n_arr, dc.fetch_ok, dc.n_verts); } } while (0)
static void sink_end_draw(void* user, const rsx_dispatch* r)
{
    (void)user; (void)r;
    /* RSX_ENGINE_VP_COS_LOG=1, a diagnostic: the first 40 draws whose vertex program
     * has a COS, as they arrive, before any of them can be dropped. */
    {
        static int on = -1, logged;
        if (on < 0) { const char* e = getenv("RSX_ENGINE_VP_COS_LOG"); on = e && *e == '1'; }
        if (on && logged < 40) {
            const u32 start = rsx_dsp_vp_start(&g.rsx);
            int cos_at = -1;
            for (u32 i = 0; start + i < 512u; i++) {
                const u32* w = (const u32*)g.rsx.vp + (start + i) * 4u;
                if (((w[1] >> 27) & 0x1Fu) == 0x10u) { cos_at = (int)i; break; }
                if (w[3] & 1u) break;
            }
            if (cos_at >= 0) {
                rsx_dsp_surface sf_;
                rsx_dsp_get_surface(&g.rsx, &sf_);
                logged++;
                fprintf(stderr, "[vp-cos] frame %u start %u cos at %d rt 0x%08X ready %d pk %u idx %u arr %u ok %d\n",
                        g.frames, start, cos_at, sf_.color_offset[0], g.ready, dc.n_packets, dc.n_idx, dc.n_arr, dc.fetch_ok);
            }
        }
    }
    if (!g.ready || !dc.n_packets || !dc.fetch_ok) { SE_DROP(1); return; }
    /* RSX_ENGINE_SKIP_DRAWS (diagnostic): drop every draw at a stage, to bound
     * what a cheaper draw path could give the frame: 1 before the vertex fetch,
     * 2 after it, 4 after the pipeline, 3 after the textures (before the
     * backend's upload and draw). */
    static int skip = -1;
    if (skip < 0) { const char* e = getenv("RSX_ENGINE_SKIP_DRAWS"); skip = e && *e >= '1' && *e <= '4' ? *e - '0' : 0; }
    if (skip == 1) return;
    if (s_skidx.on < 0) eng_skidx_init();
    if (s_skidx.on && dc.n_idx && !dc.n_arr) {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        if ((ia.location ? 1u : 0u) == s_skidx.loc && ia.offset >= s_skidx.lo && ia.offset < s_skidx.hi) {
            s_fg.ring++;
            if (g_ps3_diag_gate) { s_fg.skipped++; return; }
        }
    }
    /* Mixed geometry sources have no defined concatenation here. Reject the
     * whole group instead of drawing partial/misordered geometry. */
    if (dc.n_immediate && (dc.n_arr || dc.n_idx || dc.inl_bytes ||
                          r->inline_dropped != dc.inline_dropped_at_begin)) { SE_DROP(2); return; }

    u64 fs_t = s_fs.on > 0 ? eng_now_us() : 0;
    const u32 prim = g.rsx.current_primitive;
    /* Everything that becomes triangles -- lists, strips, fans, quads, quad
     * strips and polygons -- is REBUILT into one triangle list through an
     * index buffer. A host strip topology cannot express a restart cut, which
     * is the whole reason the reference engine rebuilds them, and rebuilding
     * is also what lets repeated references share an uploaded vertex. Points
     * and lines pass through as the guest issued them, and anything left that
     * would need an expansion this engine does not have is dropped rather
     * than drawn as something else. */
    rsx_topology topology = RSX_TOPOLOGY_TRIANGLES;
    int scratch = 0;
    const int rebuild = eng_topology_rebuild(prim, 0, &scratch) != 0;
    if (!rebuild) {
        if (rsx_primitive_needs_expansion(prim)) { SE_DROP(3); return; }
        topology = rsx_primitive_topology(prim);
        if (topology == RSX_TOPOLOGY_UNSUPPORTED) { SE_DROP(4); return; }
    }

    rsx_vertex_layout_plan layout;
    eng_vertex_layout(&layout);
    dc.want_sf = !dc.n_immediate && !dc.inl && eng_shader_fetch_on();
    dc_fetch(&layout, rebuild);
    if (!dc.n_verts || !dc.fetch_ok) { SE_DROP(5); return; }

    int indexed = 0;
    u32 n_draw = dc.n_source_refs;
    if (dc.shader_fetch) {
        indexed = 1;
        if (rebuild)
            n_draw = rsx_draw_engine_topology_index_count(prim, dc.n_source_refs,
                                                          dc.cuts, dc.n_cuts);
    } else if (rebuild) {
        if (!eng_topology_rebuild(prim, dc.refs_remapped, &indexed)) { SE_DROP(6); return; }
        n_draw = indexed
            ? rsx_draw_engine_topology_index_count(prim, dc.n_source_refs,
                                                   dc.cuts, dc.n_cuts)
            : dc.n_source_refs - dc.n_source_refs % 3u;
    }
    if (!n_draw) { SE_DROP(7); return; }
    eng_fs_lap(&fs_t, FS_FETCH);
    if (skip == 2) return;

    rsx_be_render_state rs;
    rsx_draw_engine_decode_render_state(&g.rsx, &rs);

    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (!n_targets) { SE_DROP(8); return; }
    const u32 target = targets[0];
    pd_inject(targets, n_targets);

    rsx_dsp_surface sf;
    rsx_dsp_viewport vp;
    rsx_dsp_get_surface(&g.rsx, &sf);
    rsx_dsp_get_viewport(&g.rsx, &vp);
    const u32 zslot = eng_zdepth_get(sf.zeta_location, sf.zeta_offset,
                                     sf.clip_w, sf.clip_h);
    const u32 color_mask = rs.color_mask;
    const u32 alias_drop = eng_alias_dropped(&rs, &sf, targets, n_targets);
    if (alias_drop & 1u) rs.color_mask = 0;
    const u32 forced = eng_force_ms(&sf, targets, n_targets, zslot, alias_drop);
    if (forced && !s_ms_seen_forced) s_ms_seen_forced = 1;               /* the caption's */
    if (sf.aa_sx * sf.aa_sy > 1u && (u32)s_ms_seen_game < sf.aa_sx * sf.aa_sy)
        s_ms_seen_game = (long)(sf.aa_sx * sf.aa_sy);
    if (s_sl.every) eng_sl_note(&sf, rsx_dsp_reg(&g.rsx, M_ANTI_ALIASING_CONTROL), forced);
    eng_fs_lap(&fs_t, FS_STATE);

    /* A guest program pair that will not translate has no fallback: the draw
     * is dropped, as the reference engine drops it. Substituting the built-in
     * program would draw the geometry in the wrong colours, which is harder to
     * see than a missing object and hides the translation failure. */
    int pipeline_is_fixed = 1;
    u32 tex_used = 0;
    u64 fp_hash = 0;
    rsx_vertex_layout_plan pipe_layout = layout;
    if (dc.shader_fetch) pipe_layout.stride = 0;   /* no vertex inputs */
    const u32 pipeline = eng_pipeline_get(&pipe_layout, &rs,
                                          eng_surface_format(sf.color_format),
                                          n_targets, &pipeline_is_fixed, &tex_used,
                                          &fp_hash);
    if (!pipeline) { SE_DROP(9); return; }
    if (fp_hash && eng_debug_fp(fp_hash, pipeline)) { SE_DROP(10); return; }
    if (fp_hash && !dc.shader_fetch) eng_debug_vertices(fp_hash, &layout);
    eng_fs_lap(&fs_t, FS_PIPELINE);
    if (skip == 4) return;

    /* Textures before any pipeline or target binding: a cache refresh can
     * replace a resource, and the backend is free to submit while doing it. */
    u32 textures[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES];
    u32 vtextures[RSX_BE_MAX_VERTEX_TEXTURES];
    rsx_be_sampler_desc vsamplers[RSX_BE_MAX_VERTEX_TEXTURES];
    memset(textures, 0, sizeof textures);
    memset(samplers, 0, sizeof samplers);
    memset(vtextures, 0, sizeof vtextures);
    memset(vsamplers, 0, sizeof vsamplers);
    const u32 tex_mask = sink_bind_textures(targets, n_targets, zslot, tex_used,
                                            textures, samplers);
    if (tex_mask == ENG_INVALID) { SE_DROP(11); return; }
    const u32 vtex_mask = sink_bind_vertex_textures(eng_vtex_mask(), vtextures,
                                                    vsamplers);
    eng_fs_lap(&fs_t, FS_TEXTURES);
    if (skip == 3) return;

    /* A cached fill, tagged by its generation and how it is drawn. */
    int resident = 0;
    if (g.be->geometry_tag) {
        u64 tag = 0;
        if (dc.geo_gen) {
            const u32 how[4] = { prim, n_draw, (u32)indexed, layout.stride };
            tag = eng_fnv1a(how, sizeof how, eng_fnv1a(&dc.geo_gen, sizeof dc.geo_gen,
                                                       1469598103934665603ull));
            if (!tag) tag = 1;
        }
        resident = g.be->geometry_tag(g.be->user, tag);
    }
    /* Shader-fetch indices drawn in the order they came (a triangle list, or
     * a topology that is not rebuilt) go to the backend as they are. */
    const u32* draw_indices = g.indices;
    if (dc.shader_fetch && (!rebuild || prim == RSX_PRIMITIVE_TRIANGLES)) {
        draw_indices = dc.sf_occ;
    } else if (indexed && !resident) {
        if (!dc_reserve_indices(n_draw)) return;
        draw_indices = g.indices;
        rsx_draw_engine_write_topology_indices(
                prim, dc.n_source_refs, dc.cuts, dc.n_cuts,
                dc.shader_fetch ? dc.sf_occ
                    : dc.refs_remapped ? dc.ref_remap.occurrence_to_unique : NULL,
                g.indices);
    }

    /* The transform constant block, then the viewport epilogue the vertex
     * program's tail multiplies by: RSX window coordinates mapped into the
     * host's clip space (rsx_live_draw.c:6143-6156). */
    const float W = sf.clip_w ? (float)sf.clip_w : (float)g.width;
    const float H = sf.clip_h ? (float)sf.clip_h : (float)g.height;
    /* The guest viewport is in pixels; an antialiased surface's clip is in
     * samples (aa_sx x aa_sy per pixel), so map NDC over the pixel extent. */
    const float Wv = W / (float)sf.aa_sx;
    const float Hv = H / (float)sf.aa_sy;
    float xf[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    if (vp.scale[0] != 0.0f || vp.translate[0] != 0.0f) {
        xf[0] = vp.scale[0] / (Wv * 0.5f);
        xf[1] = -(vp.scale[1] / (Hv * 0.5f));
        xf[2] = vp.scale[2];
        xf[4] = (vp.translate[0] - Wv * 0.5f) / (Wv * 0.5f);
        xf[5] = -((vp.translate[1] - Hv * 0.5f) / (Hv * 0.5f));
        xf[6] = vp.translate[2];
    }
    /* The 8 KB constant file goes to the backend only when an upload or the
     * viewport transform changed it: backends keep what was bound. With
     * RSX_ENGINE_VS_DIRTY, a backend that holds the last file gets only the
     * blocks the uploads since then changed, and the tail if it did. */
    if (eng_ct_on() && !s_ct.timing) eng_ct_const(xf);
    const int tail_same = !memcmp(g.vp_cb + RSX_DSP_NUM_CONSTANTS * 16u, xf, sizeof xf);
    const int vp_same = g.vp_cb_bound && g.vp_cb_gen == g.rsx.const_gen && tail_same;
    const int vs_ranged = !vp_same && s_vsd.mode && g.vp_cb_bound && g.be->update_vs_constants;
    u32 vs_blocks = 0;
    if (!vp_same) {
        const u64 c0 = s_ct.every > 0 ? eng_ct_ticks() : 0;
        g.vp_cb_bound = 0;          /* until bound below: an early return rebinds */
        if (vs_ranged) {
            vs_blocks = g.rsx.const_dirty;
#ifdef ENG_VS_DIRTY_STALE
            vs_blocks &= 0u - vs_blocks;               /* control: the lowest block only */
#endif
            rsx_vs_const_copy(g.vp_cb, (const u8*)g.rsx.constants, RSX_VC_BYTES, vs_blocks);
            if (s_vsd.mode == 2) eng_vs_dirty_check();
        } else {
            memcpy(g.vp_cb, g.rsx.constants, RSX_DSP_NUM_CONSTANTS * 16u);
        }
        g.rsx.const_dirty = 0;
        memcpy(g.vp_cb + RSX_DSP_NUM_CONSTANTS * 16u, xf, sizeof xf);
        if (s_ct.every > 0) { s_ct.cyc_copy += eng_ct_ticks() - c0; s_ct.n_copy++; }
    }

    /* The buffered fragment constants, then fp_alpha: the layout
     * rsx_fp_decompile_buffered_ex compiled the shader against. */
    const u32 nslots = g.fp_constants.count ? g.fp_constants.count : 1u;
    const u32 fp_bytes = (nslots + 1u) * 16u;
    if (g.fp_cb_cap < fp_bytes) {
        u8* n = (u8*)realloc(g.fp_cb, fp_bytes);
        if (!n) return;
        g.fp_cb = n;
        g.fp_cb_cap = fp_bytes;
    }
    memset(g.fp_cb, 0, fp_bytes);
    if (g.fp_constants.count)
        memcpy(g.fp_cb, g.fp_constants.values, g.fp_constants.count * 16u);
    { float* alpha = (float*)(g.fp_cb + nslots * 16u);
      alpha[0] = rsx_fp_alpha_ref(rs.alpha_ref_raw, rs.alpha_ref_format);
      /* Window convention for WPOS (rsx_fp_decompiler.c, _rsx_wpos): SET_SHADER_WINDOW
       * height in bits 0-11, origin (1 = BOTTOM) in 12-15, pixel centers (1 = INTEGER)
       * in 16-19. */
      const u32 win = rsx_dsp_reg(&g.rsx, 0x1D88);
      alpha[1] = ((win >> 12) & 0xFu) ? (float)(win & 0xFFFu) : 0.0f;
      alpha[2] = ((win >> 16) & 0xFu) ? -0.5f : 0.0f;
      alpha[3] = 0.0f; }

    s_pd_fp_hash = fp_hash;
    s_pd_nverts = dc.n_verts;
    s_pd_nrefs = dc.n_source_refs;
    pd_note(targets, n_targets, zslot, &rs, pipeline, tex_mask);
    pd_shot(targets, n_targets, 0);

    /* The depth attachment is cleared the first time it is bound, so a title
     * that never clears its shadow zeta still tests against something. */
    const u32 depth_handle = (zslot != ENG_INVALID) ? g.zdepths[zslot].handle : 0;
    if (zslot != ENG_INVALID && !g.zdepths[zslot].cleared) {
        g.be->clear_depth_stencil(g.be->user, depth_handle,
                                  RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL,
                                  1.0f, 0);
        g.zdepths[zslot].cleared = 1;
        g.zdepths[zslot].had_write = 0;
    }

    u32 handles[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i < n_targets; i++) handles[i] = g.surfaces[targets[i]].handle;
    if (eng_multisample()) {
        u32 aa_ctl = rsx_dsp_reg(&g.rsx, M_ANTI_ALIASING_CONTROL);
        if (s_force_ms_live && g.be->set_forced_samples) {    /* RSX_ENGINE_FORCE_MSAA */
            g.be->set_forced_samples(g.be->user, forced);
            if (forced) aa_ctl = eng_force_ms_control(aa_ctl);
        }
        g.be->set_sample_grid(g.be->user, sf.aa_sx ? sf.aa_sx : 1u, sf.aa_sy ? sf.aa_sy : 1u, aa_ctl);
    }
    g.be->bind_targets(g.be->user, handles, n_targets, depth_handle);
    g.be->bind_pipeline(g.be->user, pipeline);
    if (!vp_same) {
        const u64 c0 = s_ct.every > 0 ? eng_ct_ticks() : 0;
        if (vs_ranged) {
            g.be->update_vs_constants(g.be->user, g.vp_cb, ENG_VP_CB_BYTES, vs_blocks, !tail_same);
            s_vsd.ranged++;
        } else {
            g.be->bind_vs_constants(g.be->user, g.vp_cb, ENG_VP_CB_BYTES);
            s_vsd.whole++;
        }
        if (s_ct.every > 0) s_ct.cyc_bind += eng_ct_ticks() - c0;
        g.vp_cb_gen = g.rsx.const_gen;
        g.vp_cb_bound = 1;
    }
    g.be->bind_ps_constants(g.be->user, g.fp_cb, fp_bytes);
    g.be->bind_textures(g.be->user, textures, samplers, tex_mask);
    g.be->bind_vertex_textures(g.be->user, vtextures, vsamplers, vtex_mask);
    g.be->set_viewport(g.be->user, 0.0f, 0.0f, W, H);

    {
        u32 sc[4];
        eng_scissor_rect(&sf, g.surfaces[target].w, g.surfaces[target].h, sc);
        g.be->set_scissor(g.be->user, sc[0], sc[1], sc[2], sc[3]);
    }
    /* Dynamic, and deliberately outside the pipeline key. */
    g.be->set_stencil_ref(g.be->user,
                          rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu);
    /* The bounds too: a deferred renderer moves them between its light and
     * sky passes without changing anything else. Raw floats, as written. */
    if (g.be->set_depth_bounds) {
        const u32 lo = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MIN);
        const u32 hi = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MAX);
        float fmin, fmax;
        memcpy(&fmin, &lo, sizeof fmin);
        memcpy(&fmax, &hi, sizeof fmax);
        g.be->set_depth_bounds(g.be->user, fmin, fmax);
    }
    if (g.be->set_blend_constants) {
        const u32 bc = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR);
        float k[4];
        if (sf.color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16) {
            const u32 bc2 = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR2);
            k[0] = pd_half((u16)bc);  k[1] = pd_half((u16)(bc >> 16));
            k[2] = pd_half((u16)bc2); k[3] = pd_half((u16)(bc2 >> 16));
        } else {
            k[0] = (float)((bc >> 16) & 0xFFu) / 255.0f;
            k[1] = (float)((bc >>  8) & 0xFFu) / 255.0f;
            k[2] = (float)( bc        & 0xFFu) / 255.0f;
            k[3] = (float)( bc >> 24)          / 255.0f;
        }
        g.be->set_blend_constants(g.be->user, k);
    }

    /* Polygon offset: dynamic state, like the stencil reference. The
     * enable that applies is the one for what the primitive rasterises as. */
    if (g.be->set_depth_bias) {
        float slope = 0.0f, units = 0.0f;
        const u32 en = topology == RSX_TOPOLOGY_POINTS ? M_POLY_OFFSET_POINT
                     : (topology == RSX_TOPOLOGY_LINES || topology == RSX_TOPOLOGY_LINE_STRIP)
                       ? M_POLY_OFFSET_LINE : M_POLY_OFFSET_FILL;
        if (eng_poly_offset_on() && (rsx_dsp_reg(&g.rsx, en) & 1u)) {
            const u32 f = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FACTOR);
            const u32 b = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
            memcpy(&slope, &f, sizeof slope);
            memcpy(&units, &b, sizeof units);
            if (slope != slope) slope = 0.0f;   /* NaN */
            if (units != units) units = 0.0f;
        }
        g.be->set_depth_bias(g.be->user, slope, units,
                             /* SURFACE_FORMAT depth: 1 Z16, 2 Z24S8 */
                             sf.depth_format == 1u ? 16u : 24u);
    }

    const u32 uploaded = indexed ? dc.n_verts : n_draw;
    eng_fs_lap(&fs_t, FS_STATE);
    if (dc.shader_fetch)
        g.be->draw(g.be->user, topology, dc.sf.bytes, dc.sf.size, 0, draw_indices, n_draw);
    else
        g.be->draw(g.be->user, topology, dc.verts, uploaded, layout.stride,
                   indexed ? g.indices : NULL, indexed ? n_draw : 0);
    pd_shot(targets, n_targets, 1);
    if (s_fs.on > 0) { const u64 now = eng_now_us(); s_fs.be_draw_us += now - fs_t; fs_t = now; }
    /* Counted only when the draw ran the guest's OWN programs, which is what
     * the test hook means: a draw through the built-in pair is a draw, not
     * evidence that the decompile-translate-compile path worked. */
    if (!pipeline_is_fixed) g.guest_draws++;
    g.draws++;
    if (s_fg.on > 0) { s_fg.verts += dc.n_verts; s_fg.refs += dc.n_source_refs; }

    if (color_mask) {
        u32 wrote[RSX_BE_MAX_COLOR_TARGETS], n = 0;
        for (u32 i = 0; i < n_targets; i++) if (!(alias_drop >> i & 1u)) wrote[n++] = targets[i];
        if (n) eng_surfaces_wrote(wrote, n);
    }
    if (zslot != ENG_INVALID && rs.depth_test && rs.depth_write) {
        g.zdepths[zslot].had_write = 1;
        eng_zdepth_wrote(zslot, &sf);
    }
}

static void sink_clear(void* user, const rsx_dispatch* r, u32 mask)
{
    (void)user; (void)r;
    if (!g.ready) return;
    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (!n_targets) return;
    if (pd_capturing()) {
        rsx_dsp_surface zs;
        rsx_dsp_get_surface(&g.rsx, &zs);
        pd_note(targets, n_targets,
                eng_zdepth_get(zs.zeta_location, zs.zeta_offset, zs.clip_w, zs.clip_h),
                NULL, 0, 0);
    }

    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    if (mask & (RSX_CLEAR_COLOR_R | RSX_CLEAR_COLOR_G |
                RSX_CLEAR_COLOR_B | RSX_CLEAR_COLOR_A)) {
        const u32 c = rsx_dsp_clear_color(&g.rsx);
        const float rgba[4] = {
            (float)((c >> 16) & 0xFF) / 255.0f,
            (float)((c >>  8) & 0xFF) / 255.0f,
            (float)( c        & 0xFF) / 255.0f,
            (float)((c >> 24) & 0xFF) / 255.0f,
        };
        /* Every target the set names, not only A: a deferred pass clears its
         * whole G-buffer in one CLEAR_SURFACE, and B, C and D would otherwise
         * keep whatever the last frame left in them. Each only where the
         * clip and the scissor let the clear through (eng_clear_rect). */
        int wrote = 0;
        for (u32 i = 0; i < n_targets; i++) {
            const eng_surface* s = &g.surfaces[targets[i]];
            u32 rc[4];
            const int part = eng_clear_rect(&sf, s->w, s->h, rc);
            if (!part) continue;
            if (part == 2 && g.be->clear_color_rect) {
                eng_log_rect_clear("colour", rc, s->w, s->h);
                g.be->clear_color_rect(g.be->user, s->handle, rgba,
                                       rc[0], rc[1], rc[2], rc[3]);
            } else
                g.be->clear_color(g.be->user, s->handle, rgba);
            wrote = 1;
        }
        if (wrote) eng_surfaces_wrote(targets, n_targets);
    }
    if (mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL)) {
        const u32 zslot = eng_zdepth_get(sf.zeta_location, sf.zeta_offset,
                                         sf.clip_w, sf.clip_h);
        if (zslot == ENG_INVALID) return;
        /* A depth target is at least the canvas (eng_zdepth_get), so a
         * shadow map's clip is smaller than it all the same; a clear that
         * covers everything the zeta was ever bound with is a whole clear,
         * which the backend folds into the next pass. */
        const eng_zdepth* z = &g.zdepths[zslot];
        u32 rc[4];
        const int part = eng_clear_rect(&sf, z->w, z->h, rc);
        if (!part) return;
        const int partial = part == 2 && g.be->clear_depth_stencil_rect &&
                            !(rc[0] == 0 && rc[1] == 0 &&
                              rc[2] >= z->ext_w && rc[3] >= z->ext_h);
        u32 flags = 0;
        if (mask & RSX_CLEAR_DEPTH)   flags |= RSX_BE_CLEAR_DEPTH;
        if (mask & RSX_CLEAR_STENCIL) flags |= RSX_BE_CLEAR_STENCIL;
        /* ZSTENCIL_CLEAR_VALUE is laid out as the zeta is: depth24 << 8 |
         * stencil8 for Z24S8, a bare depth16 for Z16 (SURFACE_FORMAT depth
         * field 1). Read as Z24S8, a Z16 surface's 0xFFFF -- its far plane --
         * would clear it to 255/16777215, nearly the near plane, and every
         * LESS or LEQUAL draw into it would then fail. The nv40 reset
         * 0xFFFFFF00 seeded by rsx_dispatch_init clears to 1.0 / 0, and the
         * FIFO walker writes it again at every flip, as the RSX does. A 0 is
         * the near plane: a title that sets 0 and never writes the register
         * again gets the far plane back from the next flip, not from here. */
        const u32 zs = rsx_dsp_reg(&g.rsx, M_ZSTENCIL_CLEAR);
        const int z16 = sf.depth_format == 1u;
        const float depth = z16 ? (float)(zs & 0xFFFFu) / 65535.0f
                                : (float)(zs >> 8) / 16777215.0f;
        const u32 handle = g.zdepths[zslot].handle;
        if (partial) {
            eng_log_rect_clear("depth", rc, z->w, z->h);
            /* The rest of a target nothing initialised yet starts as the
             * first bind would leave it (sink_end). */
            if (!g.zdepths[zslot].cleared)
                g.be->clear_depth_stencil(g.be->user, handle,
                                          RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL,
                                          1.0f, 0);
            g.be->clear_depth_stencil_rect(g.be->user, handle, flags, depth,
                                           z16 ? 0 : (u8)(zs & 0xFFu),
                                           rc[0], rc[1], rc[2], rc[3]);
        } else {
            g.be->clear_depth_stencil(g.be->user, handle, flags,
                                      depth, z16 ? 0 : (u8)(zs & 0xFFu));
        }
        g.zdepths[zslot].cleared = 1;
        if (mask & RSX_CLEAR_DEPTH) {
            /* A clear invalidates the older published depth image; the next
             * texture consumer resolves the newly written pass exactly once.
             * Past a partial clear the rest still holds what was drawn. */
            if (!partial) g.zdepths[zslot].had_write = 0;
            g.zdepths[zslot].snapshot_valid = 0;
            eng_zdepth_wrote(zslot, &sf);
        }
    }
}

/* Resolve a flip's buffer id to a REGISTERED surface rather than whatever is
 * currently bound: the live target at that instant is often an offscreen
 * shadow or post-process surface, and copying it presents black despite the
 * scene's draws having executed (rsx_live_draw.c:7557-7570). */
static u32 eng_present_surface(u32 buffer_id)
{
    if (buffer_id < 8 && g.display_buffers[buffer_id].valid) {
        const eng_display_buffer* d = &g.display_buffers[buffer_id];
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == d->location &&
                g.surfaces[i].offset == d->offset)
                return i;
    }
    return eng_current_surface();
}

static void eng_fs_emit(void)
{
    rsx_be_frame_stats bs;
    memset(&bs, 0, sizeof bs);
    if (g.be->frame_stats) g.be->frame_stats(g.be->user, &bs);
    u32 submits = 0;
    u64 wait_us = 0;
    for (int c = 0; c < RSX_BE_CAUSE_COUNT; c++) { submits += bs.submits[c]; wait_us += bs.wait_us[c]; }
    const u64 now = eng_now_us();
    const double ms = s_fs.last_us ? (double)(now - s_fs.last_us) / 1000.0 : 0.0;
    s_fs.last_us = now;
    fprintf(s_fs.f, "%u,%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%u,%llu,%u,%llu,%u,%u,%u,%.3f",
            g.frames, ms, g.draws, (double)s_fs.draw_us / 1000.0,
            (double)s_fs.stage_us[FS_FETCH] / 1000.0, (double)s_fs.stage_us[FS_PIPELINE] / 1000.0,
            (double)s_fs.stage_us[FS_TEXTURES] / 1000.0, (double)s_fs.stage_us[FS_STATE] / 1000.0,
            (double)s_fs.be_draw_us / 1000.0,
            s_fs.syncs, s_fs.readbacks, (unsigned long long)(s_fs.readback_bytes >> 10),
            s_fs.uploads, (unsigned long long)(s_fs.upload_bytes >> 10), s_fs.pipelines,
            bs.passes, submits, (double)wait_us / 1000.0);
    for (int c = 0; c < RSX_BE_CAUSE_COUNT; c++)
        fprintf(s_fs.f, ",%u,%.3f", bs.submits[c], (double)bs.wait_us[c] / 1000.0);
    fprintf(s_fs.f, ",%.3f\n", (double)now / 1000.0);   /* t_ms: UTC, as `date +%s%N` / 1e6 */
    fflush(s_fs.f);
    s_fs.draw_us = s_fs.be_draw_us = 0;
    memset(s_fs.stage_us, 0, sizeof s_fs.stage_us);
    s_fs.syncs = s_fs.readbacks = s_fs.uploads = s_fs.pipelines = 0;
    s_fs.readback_bytes = s_fs.upload_bytes = 0;
}

static void sink_end(void* user, const rsx_dispatch* r)
{
    const u64 t0 = s_fs.on > 0 ? eng_now_us() : 0;
#ifndef ENG_DTX_STALE
    s_dtx_have = 0;
#endif
    s_dtx_ok = 1;
    s_dprog.ok = 0; s_dprog_on = 1;
    sink_end_draw(user, r);
    s_dtx_ok = 0;
    s_dprog_on = 0;
    if (s_fs.on > 0) s_fs.draw_us += eng_now_us() - t0;
}

static void eng_present(u32 buffer_id)
{
    if (!g.ready) return;
    rsx_draw_engine_guest_fence();
    const u32 target = eng_present_surface(buffer_id);
    if (target == ENG_INVALID) return;
    g.surfaces[target].last_use = g.frames;
    if (getenv("PS3RECOMP_METAL_FRAME_DUMP") && g.frames % 120 == 0) {
        u32 current = eng_current_surface();
        fprintf(stderr, "[rsx capture] frame=%u buffer=%u selected=%u current=%u draws=%u surfaces=%u\n",
                g.frames, buffer_id, target, current, g.guest_draws, g.n_surfaces);
        for (u32 i = 0; i < g.n_surfaces; ++i)
            fprintf(stderr, "[rsx capture] surface %u loc=%u offset=%08X size=%ux%u handle=%u\n",
                    i, g.surfaces[i].location, g.surfaces[i].offset,
                    g.surfaces[i].w, g.surfaces[i].h, g.surfaces[i].handle);
    }
    pd_present(target);
    g.last_present_surface = target;
    g.be->present(g.be->user, g.surfaces[target].handle);
    if (eng_fs_on()) eng_fs_emit();
    if (s_fg.on < 0) eng_skidx_init();
    if (s_fg.on > 0) {
        fprintf(s_fg.f, "%u,%u,%llu,%llu,%u,%u,%.3f\n", g.frames, g.draws, (unsigned long long)s_fg.verts,
                (unsigned long long)s_fg.refs, s_fg.ring, s_fg.skipped, (double)eng_now_us() / 1000.0);
        fflush(s_fg.f);
        s_fg.verts = s_fg.refs = 0;
        s_fg.ring = s_fg.skipped = 0;
    }
    eng_memdump();
    if (s_sl.every) eng_sl_emit();
    if (eng_rb_on()) eng_rb_emit(g.frames);
    if (eng_ft_on()) eng_ft_emit(g.frames);
    if (eng_ct_on()) eng_ct_frame();
    /* The check modes' counts, every 600 presents. */
    if ((s_vsd.mode == 2 || s_pmst.mode == 2) && g.frames % 600u == 0u)
        fprintf(stderr, "[rsx engine] checks at frame %u: vs constants %u by blocks, %u whole, %u differ;"
                        " pipeline memo %u hits, %u misses, %u wrong, %u keys by groups differ\n",
                g.frames, s_vsd.ranged, s_vsd.whole, s_vsd.wrong, s_pmst.hits, s_pmst.misses,
                s_pmst.wrong, s_pk.stale);
    if (s_texhash_full_check && g.frames % 600u == 0u)
        fprintf(stderr, "[rsx engine] checks at frame %u: textures up to %u bytes hashed instead of the write"
                        " watch %u, watch checks %u; the watch beside them: written with the same hash %u,"
                        " unwritten with a different hash %u (and %u after the engine's own write, %u written while hashing)\n",
                g.frames, s_texhash_full_max, s_thst.hashed, s_thst.ww, s_thst.written_same, s_thst.findings,
                s_thst.after_rewrite, s_thst.while_hashing);
    g.frames++;
    g.last_guest_draws = g.guest_draws;
    g.guest_draws = 0;
    g.last_draws = g.draws;
    g.draws = 0;
    eng_force_ms_frame();               /* RSX_ENGINE_FORCE_MSAA switched: from this frame on */
}

static void sink_flip(void* user, const rsx_dispatch* r, u32 arg)
{
    (void)user; (void)r;
    g.last_flip_buffer = arg & 7u;
    eng_present(g.last_flip_buffer);
}

/* ---- public API ---------------------------------------------------------- */

void rsx_draw_engine_set_backend(const rsx_draw_backend* backend)
{
    g.be = backend;
    s_eng_ms = -1;
}

void rsx_draw_engine_set_default(int on)
{
    g.default_on = on;
}

int rsx_draw_engine_enabled(void)
{
    static int cached = -1;
    static int env_seen = 0;
    static int env_on = 0;
    if (!env_seen) {
        const char* e = getenv("PS3RECOMP_RSX_ENGINE");
        env_seen = 1;
        if (e && *e) env_on = (strcmp(e, "dispatch") == 0) ? 1 : -1;
    }
    /* The environment is authoritative in both directions; without it the
     * backend's own default decides. Cached after the first backend has
     * registered, so the FIFO walker pays one compare. */
    const int on = env_on > 0 ? 1 : (env_on < 0 ? 0 : g.default_on);
    if (!g.be) return 0;
    if (cached < 0) cached = on;
    return cached;
}

static int s_run_hold;          /* RSX_ENGINE_RUN_HOLD, see eng_run_lock */

int rsx_draw_engine_init(u32 width, u32 height)
{
    if (!g.be) return -1;
    g.width  = width  ? width  : 1280;
    g.height = height ? height : 720;
    { const char* e = getenv("PS3RECOMP_ENG_TEXHASH_FULL");
      s_texhash_full_always = e && *e && strcmp(e, "0") != 0; }
    { const char* e = getenv("PS3RECOMP_ENG_DEPTH_VIA_GUEST");
      s_depth_via_guest = e && *e && strcmp(e, "0") != 0; }
    { const char* e = getenv("PS3RECOMP_ENG_WRITE_COLOR");
      s_write_color = e && *e ? atoi(e) : 0; }
    { const char* e = getenv("RSX_ENGINE_SF_DIRECT");
      s_sf_direct = !e || *e != '0'; }
    { const char* e = getenv("RSX_ENGINE_RUN_HOLD");
      s_run_hold = e && *e == '1'; }
    { const char* e = getenv("RSX_ENGINE_VS_DIRTY");
      memset(&s_vsd, 0, sizeof s_vsd);
      s_vsd.mode = e && (*e == '1' || *e == '2') ? *e - '0' : 0; }
    { const char* e = getenv("RSX_ENGINE_PM_GROUPS");
      s_pk_mode = e && *e == '1';
      eng_pk_reset(); }
    { const char* e = getenv("RSX_ENGINE_TEXHASH_FULL_MAX");
      s_texhash_full_max = e && *e ? (u32)strtoul(e, NULL, 0) : 0u;
      e = getenv("RSX_ENGINE_TEXHASH_FULL_CHECK");
      s_texhash_full_check = e && *e == '1';
      memset(&s_thst, 0, sizeof s_thst); }
    eng_lod_bias_read();
    if (!s_lod_bias) fprintf(stderr, "[rsx engine] RSX_ENGINE_LOD_BIAS=0: texture LOD bias not applied\n");
    { const char* e = getenv("RSX_ENGINE_SURF_LOG");
      memset(&s_sl, 0, sizeof s_sl);
      s_sl.every = e && *e ? (u32)strtoul(e, NULL, 0) : 0u; }
    eng_force_ms_read();
#ifdef _WIN32
    if (!s_eng_cs_up) { InitializeCriticalSection(&s_eng_cs); s_eng_cs_up = 1; }
    if (s_write_color == 2) {
        static PVOID handler;
        if (!handler) handler = AddVectoredExceptionHandler(1, eng_wc_fault);
        s_wc_lazy = handler != NULL;
        if (s_wc_lazy) g_vm_protect_resolve = eng_wc_resolve_hook;
    }
#endif
    g.vp_cb = (u8*)calloc(1, ENG_VP_CB_BYTES);
    if (!g.vp_cb) return -1;
    g.vp_cb_bound = 0;
    if (g.be->init && g.be->init(g.be->user, g.width, g.height) != 0) {
        free(g.vp_cb); g.vp_cb = NULL;
        return -1;
    }
    if (s_force_ms) s_force_ms_want = s_force_ms = eng_force_ms_fit(s_force_ms);   /* 4 -> 2 if it must */
    rsx_dispatch_sink sink;
    memset(&sink, 0, sizeof sink);
    sink.clear            = sink_clear;
    sink.begin            = sink_begin;
    sink.end              = sink_end;
    sink.draw_arrays      = sink_draw_arrays;
    sink.draw_index_array = sink_draw_index;
    sink.inline_array     = sink_inline_array;
    sink.immediate_vertex = sink_immediate_vertex;
    sink.flip             = sink_flip;
    rsx_dispatch_init(&g.rsx, &sink);
    g.ready = 1;
    /* Display buffers the title registered before the backend came up. */
    cellGcm_replay_display_buffers_to_engine();
    fprintf(stderr, "[rsx engine] register-file draw engine up (%ux%u)\n",
            g.width, g.height);
    return 0;
}

void rsx_draw_engine_shutdown(void)
{
    if (!g.be) return;
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_SHUTDOWN);
    if (s_fs.f) { fclose(s_fs.f); s_fs.f = NULL; }
    s_fs.on = -1;
    s_fs.last_us = 0;
    for (u32 i = 0; i < g.n_textures; i++)
        if (g.textures[i].handle) g.be->texture_release(g.be->user, g.textures[i].handle);
    eng_subrect_release_all();
    for (u32 i = 0; i < g.n_pipelines; i++)
        if (g.pipelines[i].handle) g.be->pipeline_release(g.be->user, g.pipelines[i].handle);
    ENG_LOCK();
    for (u32 i = 0; i < ENG_MAX_SURFACES; i++) { eng_wc_unlock(i); s_wc[i].newer = 0; }
    s_wc_lazy = 0;
#ifdef _WIN32
    if (g_vm_protect_resolve == eng_wc_resolve_hook) g_vm_protect_resolve = NULL;
#endif
    ENG_UNLOCK();
    for (u32 i = 0; i < g.n_surfaces; i++) {
        if (g.surfaces[i].feedback) g.be->texture_release(g.be->user, g.surfaces[i].feedback);
        if (g.surfaces[i].mip_chain) g.be->texture_release(g.be->user, g.surfaces[i].mip_chain);
        if (g.surfaces[i].handle) g.be->color_target_release(g.be->user, g.surfaces[i].handle);
    }
    for (u32 i = 0; i < g.n_zdepths; i++) {
        if (g.zdepths[i].conv) g.be->texture_release(g.be->user, g.zdepths[i].conv);
        if (g.zdepths[i].handle) g.be->depth_target_release(g.be->user, g.zdepths[i].handle);
    }
    if (g.ready && g.be->shutdown) g.be->shutdown(g.be->user);

    rsx_draw_engine_set_guest_memory(NULL, NULL);
    eng_vcache_free();
    free(dc.refs); free(dc.cuts); free(dc.verts); free(dc.immediate);
    rsx_vertex_shader_fetch_free(&dc.sf);
    free(dc.sf_occ); dc.sf_occ = NULL; dc.sf_occ_cap = 0;
    free(dc.arr); free(dc.idx);
    rsx_vertex_remap_destroy(&dc.ref_remap);
    memset(&dc, 0, sizeof dc);
    free(g.tex_staging); free(g.vp_cb); free(g.fp_cb); free(g.indices);
    eng_fp_memo_free();
    memset(s_pm, 0, sizeof s_pm);
    s_tgt_ok = 0;
    s_pmst.mode = -1;
    s_pmst.hits = s_pmst.misses = s_pmst.wrong = s_pmst.clock = 0;
    const rsx_draw_backend* be = g.be;
    memset(&g, 0, sizeof g);
    g.be = be;
}

/* The FIFO thread's engine lock; RSX_ENGINE_RB_STATS counts its waits. */
static void eng_method_lock(void)
{
#ifdef _WIN32
    if (eng_rb_on() && s_eng_cs_up) {
        s_rb.fifo_tid = GetCurrentThreadId();
        if (!TryEnterCriticalSection(&s_eng_cs)) {
            const u64 t0 = eng_now_us();
            EnterCriticalSection(&s_eng_cs);
            s_rb.lock_wait_us += eng_now_us() - t0; s_rb.lock_waits++;
        }
        return;
    }
#endif
    ENG_LOCK();
}

void rsx_draw_engine_method(u32 method, u32 arg)
{
    if (!g.ready) return;
    /* The subchannel is a binding slot, not an engine selector, and a title
     * whose SPU-built command lists bind NV4097 elsewhere would otherwise
     * store its state in the wrong register bank.  Standard NV4097 methods
     * (< 0x2000) strip the subchannel with & 0x1FFC.  Driver methods
     * (0xE9xx, 0xEBxx) encode the subchannel bits as part of the address;
     * preserve them with the wider mask. */
    u32 m = (method >= 0xE000u) ? (method & 0xFFFCu) : (method & 0x1FFCu);
    eng_method_lock();
    rsx_dispatch_method(&g.rsx, m, arg);
    ENG_UNLOCK();
}

/* The walker's run path: `count` big-endian words at `be` for 3D methods
 * below 0x2000 (subchannel bits allowed), incrementing or not. The same as
 * rsx_draw_engine_method on each word, under one lock. */
/* RSX_ENGINE_RUN_HOLD=1 (read at init): rsx_draw_engine_method_run keeps the
 * engine lock when it returns, for the next run, until
 * rsx_draw_engine_run_release; a frame is some 16000 runs in WipEout HD, each
 * of which took and gave back the lock. Between runs it lets go for a thread
 * waiting at ENG_LOCK and takes the lock again once that thread has it. */
static int s_run_hold;          /* the switch */
/* This thread has the lock from an earlier run. */
#ifdef _WIN32
static __declspec(thread) int s_run_held;
#endif

static void eng_run_lock(void)
{
#ifdef _WIN32
    if (s_run_hold && s_eng_cs_up) {
        if (s_run_held) {
            if (!s_eng_want) return;
            s_run_held = 0;
            LeaveCriticalSection(&s_eng_cs);
            const u64 t0 = eng_now_us();
            while (s_eng_want && eng_now_us() - t0 < 5000u) SwitchToThread();
        }
        eng_method_lock();
        s_run_held = 1;
        return;
    }
#endif
    eng_method_lock();
}

static void eng_run_unlock(void)
{
#ifdef _WIN32
    if (s_run_held) return;
#endif
    ENG_UNLOCK();
}

void rsx_draw_engine_run_release(void)
{
#ifdef _WIN32
    if (!s_run_held) return;
    s_run_held = 0;
    LeaveCriticalSection(&s_eng_cs);
#endif
}

void rsx_draw_engine_method_run(u32 method, u32 count, const u8* be, int incr)
{
    if (!g.ready || !count) return;
    const u32 m = method & 0x1FFCu;
    eng_run_lock();
    if (!incr || m + count * 4u <= 0x2000u) {
        rsx_dispatch_run(&g.rsx, m, count, be, incr);
    } else {
        /* An incrementing run past 0x1FFC wraps under the per-word mask. */
        for (u32 i = 0; i < count; i++) {
            const u8* p = be + i * 4u;
            rsx_dispatch_method(&g.rsx, (method + i * 4u) & 0x1FFCu,
                                ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3]);
        }
    }
    eng_run_unlock();
}

u32 rsx_draw_engine_fifo_span(const u8* be, u32 words, rsx_fifo_span* sp)
{
    sp->units = sp->headers = sp->last = 0;
    if (!g.ready || !words) return 0;
#ifdef _WIN32
    sp->yield = (const volatile long*)&s_eng_want;
#else
    sp->yield = NULL;
#endif
    eng_run_lock();
    const u32 n = rsx_dispatch_fifo_span(&g.rsx, be, words, sp);
    eng_run_unlock();
    return n;
}

void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height)
{
    if (buffer_id >= 8) return;
    eng_display_buffer* d = &g.display_buffers[buffer_id];
    d->location = location;
    d->offset = offset;
    d->pitch = pitch;
    d->width = width;
    d->height = height;
    d->valid = width && height;
}

void rsx_draw_engine_flush(void)
{
    ENG_LOCK();
    if (g.ready && g.be->submit_and_wait) eng_sync_guest();
    ENG_UNLOCK();
}

void rsx_draw_engine_present(void)
{
    /* A host that drives the flip itself gets whichever buffer the guest's
     * own last flip named, and display buffer 0 before there has been one:
     * a runner that both consumes 0xE944 and calls here would otherwise
     * re-present a double-buffered title's OTHER scanout. Presenting twice is
     * harmless either way -- the engine never clears the surface, so a second
     * present just blits the same image again. */
    ENG_LOCK();
    eng_present(g.last_flip_buffer);
    ENG_UNLOCK();
}

void rsx_draw_engine_present_buffer(u32 buffer_id)
{
    ENG_LOCK();
    g.last_flip_buffer = buffer_id & 7u;
    eng_present(g.last_flip_buffer);
    ENG_UNLOCK();
}

void rsx_draw_engine_note_flip(u32 buffer_id)
{
    g.last_flip_buffer = buffer_id & 7u;
}

u32 rsx_draw_engine_guest_draws(void)
{
    return g.last_guest_draws;
}

u32 rsx_draw_engine_last_draws(void)
{
    return g.last_draws;
}

u32 rsx_draw_engine_readback_center(void)
{
    if (!g.ready || !g.be->readback) return 0;
    const u32 slot = g.last_present_surface;
    if (slot >= g.n_surfaces) return 0;
    const eng_surface* s = &g.surfaces[slot];
    if (!s->handle || s->fmt != RSX_BE_FMT_R8G8B8A8 || !s->w || !s->h) return 0;
    u8 px[4] = { 0, 0, 0, 0 };
    g.be->readback(g.be->user, s->handle, s->w / 2u, s->h / 2u, 1, 1, px, 4);
    /* Decoded rows are R,G,B,A; the guest's own clear colour is A8R8G8B8, and
     * a host comparing the two wants them in the same order. */
    return ((u32)px[3] << 24) | ((u32)px[0] << 16) |
           ((u32)px[1] << 8)  |  (u32)px[2];
}
