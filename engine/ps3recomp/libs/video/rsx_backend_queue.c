/* ps3recomp - the draw engine's backend calls on a second thread.
 * See rsx_backend_queue.h. */
#include "rsx_backend_queue.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <immintrin.h>
typedef HANDLE bq_event;
static bq_event bq_event_new(void) { return CreateEventA(NULL, FALSE, FALSE, NULL); }
static void bq_event_set(bq_event e) { SetEvent(e); }
static void bq_event_wait(bq_event e) { WaitForSingleObject(e, INFINITE); }
static void bq_event_wait_ms(bq_event e, unsigned ms) { WaitForSingleObject(e, ms); }
static void bq_event_free(bq_event e) { if (e) CloseHandle(e); }
static u64 bq_now_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (u64)(t.QuadPart * 1000000ll / f.QuadPart);
}
#define bq_pause() _mm_pause()
#else
#include <pthread.h>
#include <time.h>
typedef struct { pthread_mutex_t m; pthread_cond_t c; int set; }* bq_event;
static bq_event bq_event_new(void)
{
    bq_event e = calloc(1, sizeof *e);
    if (e) { pthread_mutex_init(&e->m, NULL); pthread_cond_init(&e->c, NULL); }
    return e;
}
static void bq_event_set(bq_event e)
{
    pthread_mutex_lock(&e->m); e->set = 1; pthread_cond_signal(&e->c); pthread_mutex_unlock(&e->m);
}
static void bq_event_wait(bq_event e)
{
    pthread_mutex_lock(&e->m);
    while (!e->set) pthread_cond_wait(&e->c, &e->m);
    e->set = 0;
    pthread_mutex_unlock(&e->m);
}
static void bq_event_wait_ms(bq_event e, unsigned ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)ms * 1000000l;
    if (ts.tv_nsec >= 1000000000l) { ts.tv_sec++; ts.tv_nsec -= 1000000000l; }
    pthread_mutex_lock(&e->m);
    if (!e->set) pthread_cond_timedwait(&e->c, &e->m, &ts);
    e->set = 0;
    pthread_mutex_unlock(&e->m);
}
static void bq_event_free(bq_event e)
{
    if (!e) return;
    pthread_mutex_destroy(&e->m); pthread_cond_destroy(&e->c); free(e);
}
static u64 bq_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000ull + (u64)ts.tv_nsec / 1000u;
}
#if defined(__x86_64__) || defined(__i386__)
#define bq_pause() __builtin_ia32_pause()
#else
#define bq_pause() ((void)0)
#endif
#endif

/* ---- operations ---------------------------------------------------------- */
#define BQ_OPS(X) \
    X(PAD) X(STOP) \
    X(BIND_TARGETS) X(BIND_PIPELINE) X(BIND_VS) X(BIND_PS) X(BIND_TEX) X(BIND_VTEX) \
    X(VIEWPORT) X(SCISSOR) X(STENCIL_REF) X(DEPTH_BOUNDS) X(BLEND_CONST) X(DEPTH_BIAS) \
    X(SAMPLE_GRID) X(FORCED_SAMPLES) X(FORCED_SWITCH) X(DRAW) X(STAGE) X(GEO_UNTAG) X(CLEAR_COLOR) X(CLEAR_DS) X(CLEAR_COLOR_RECT) \
    X(CLEAR_DS_RECT) X(TEX_RELEASE) X(COLOR_RELEASE) X(DEPTH_RELEASE) X(PIPE_RELEASE) \
    /* from here: the caller waits for the ring and runs it itself */ \
    X(S_INIT) X(S_SHUTDOWN) X(S_SUBMIT) X(S_TEX_CREATE) X(S_TEX_UPLOAD) X(S_COLOR_CREATE) \
    X(S_COLOR_WRITE) X(S_SURFACE_VIEW) X(S_DEPTH_CREATE) X(S_DEPTH_SNAPSHOT) X(S_PIPE_CREATE) \
    X(S_GEO_TAG) X(S_PRESENT) X(S_READBACK) X(S_DEPTH_READBACK) X(S_COLOR_SNAPSHOT) \
    X(S_TEX_COPY_TARGET) X(S_SRGB_VIEW) X(S_TEX_CREATE_3D) X(S_TEX_UPLOAD_3D) X(S_DEPTH_AS_COLOR) \
    X(S_FRAME_STATS) X(S_READBACK_BEGIN) X(S_BIG_DRAW)
enum {
#define X(n) BQ_##n,
    BQ_OPS(X)
#undef X
    BQ_N
};
static const char* const s_op_name[BQ_N] = {
#define X(n) #n,
    BQ_OPS(X)
#undef X
};

typedef struct { u32 op, bytes; u64 pad; } bq_rec;          /* 16 bytes; args follow */
#define BQ_ALIGN(n) (((n) + 15u) & ~15u)

static struct {
    int mode;                         /* 0 off, 1 thread, 2 count */
    int stats;
    const rsx_draw_backend* in;
    rsx_draw_backend out;
    u8* ring;
    u64 size;                         /* bytes, a power of two */
    /* Each side's words on their own cache lines. */
    char pad0[64];
    u64 wr;                           /* producer: end of what it has written */
    u64 tail_seen;                    /* producer: a tail it has read */
    char pad1[64];
    u64 head;                         /* published end; the executor runs up to it */
    int drain_waiting;
    char pad2[64];
    u64 done;                         /* executor: everything before it has run */
    u64 tail;                         /* everything before it may be overwritten: `done`, or `hold` */
    u64 hold;                         /* a staged draw's bytes start here and are still to be drawn */
    int sleeping;
    char pad3[64];
    const u8* stage_ptr;              /* producer: the room last handed out, until its draw */
    u32 stage_bytes;
    u8* spill; u32 spill_cap;         /* that room's bytes, when the ring had to take it back */
    int stage_spilled;
    bq_event ev_work, ev_empty;
    int thread_up;
#ifdef _WIN32
    HANDLE thread;
#else
    pthread_t thread;
#endif
    int resident;                     /* the last geometry_tag answered 1 */
    int gated;                        /* RSX_BE_QUEUE=late: queue only while the gate is open */
    int open;                         /* producer: calls queue now; else they run on the caller */
    long gate_max;
    int be_room;                      /* a room of the backend's own is out, until its draw */
    u64 gate_flips, direct_draws;
    u32 queued_since_sync;
    /* statistics, producer side unless noted */
    u64 n[BQ_N], waits[BQ_N], wait_us, full_waits, frames, bytes;
    u64 waits_total, memo_hits, staged, stage_spills, spills_total;
    u64 busy_us;                      /* consumer */
} q;

#define BE (q.in)
#define U  (q.in->user)

/* The host's count of busy worker threads (rsx_backend_queue_gate); outlives a re-wrap. */
static const volatile long* s_gate_busy;

/* ---- the ring ------------------------------------------------------------ */
static u64 ld(const u64* p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void st(u64* p, u64 v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }

/* Hand the executor everything written so far. Records are published a draw
 * at a time: a publish per call cost the caller more than the calls did. */
static void bq_publish(void)
{
    if (q.head == q.wr) return;
    st(&q.head, q.wr);
    if (__atomic_load_n(&q.sleeping, __ATOMIC_SEQ_CST)) bq_event_set(q.ev_work);
}

#define BQ_NO_HOLD (~0ull)

/* Wait until the executor has run everything published. More than one thread
 * may wait (the engine's caller under its lock, and rsx_backend_queue_drain
 * from a thread that holds nothing): the event wakes one, so each wait is
 * bounded and looks again. */
static void bq_wait_run(void)
{
    if (ld(&q.done) == ld(&q.head)) return;
    for (int i = 0; i < 4000 && ld(&q.done) != ld(&q.head); i++) bq_pause();
    while (ld(&q.done) != ld(&q.head)) {
        __atomic_add_fetch(&q.drain_waiting, 1, __ATOMIC_SEQ_CST);
        if (ld(&q.done) != ld(&q.head)) bq_event_wait_ms(q.ev_empty, 1);
        __atomic_sub_fetch(&q.drain_waiting, 1, __ATOMIC_SEQ_CST);
    }
}

/* The producer's: publish, then wait. */
static void bq_wait_empty(void)
{
    bq_publish();
    if (ld(&q.done) == q.head) return;
    const u64 t0 = q.stats ? bq_now_us() : 0;
    bq_wait_run();
    if (q.stats) q.wait_us += bq_now_us() - t0;
}

/* Room for one record of `bytes` (16-aligned, at most a quarter of the ring),
 * contiguous. The record is published by bq_commit. */
static bq_rec* bq_reserve(u32 op, u32 bytes)
{
    for (;;) {
        const u64 at = q.wr & (q.size - 1u), to_end = q.size - at;
        const u64 need = to_end < bytes ? to_end + bytes : bytes;
        if (q.size - (q.wr - q.tail_seen) < need) {
            q.tail_seen = ld(&q.tail);
            if (q.size - (q.wr - q.tail_seen) < need) {
                q.full_waits++;
                bq_wait_empty();
                /* Everything has run and the executor is at rest. A staged
                 * draw's bytes may still hold the ring back (its draw has not
                 * come, or never will): keep them aside and let go. */
                if (ld(&q.hold) != BQ_NO_HOLD) {
                    if (q.stage_ptr && !q.stage_spilled) {
                        if (q.stage_bytes > q.spill_cap) {
                            free(q.spill);
                            q.spill = (u8*)malloc(q.stage_bytes);
                            q.spill_cap = q.spill ? q.stage_bytes : 0;
                        }
                        if (q.spill) memcpy(q.spill, q.stage_ptr, q.stage_bytes);
                        q.stage_spilled = 1;
                        q.stage_spills++; q.spills_total++;
                    }
                    st(&q.hold, BQ_NO_HOLD);
                    st(&q.tail, q.head);
                }
                q.tail_seen = q.head;
            }
            continue;
        }
        if (to_end < bytes) {
            bq_rec* p = (bq_rec*)(q.ring + at);
            p->op = BQ_PAD; p->bytes = (u32)to_end;
            q.wr += to_end;
            continue;
        }
        bq_rec* r = (bq_rec*)(q.ring + at);
        r->op = op; r->bytes = bytes;
        return r;
    }
}

static void bq_commit(const bq_rec* r)
{
    q.bytes += r->bytes;
    q.queued_since_sync++;
    q.wr += r->bytes;
    if (r->op == BQ_DRAW || (r->op >= BQ_CLEAR_COLOR && r->op <= BQ_CLEAR_DS_RECT)) bq_publish();
}

/* ---- records ------------------------------------------------------------- */
typedef struct { u32 n, depth; u32 s[RSX_BE_MAX_COLOR_TARGETS]; } a_targets;
typedef struct { u32 a, b, c, d; } a_u4;
typedef struct { float a, b, c, d; } a_f4;
typedef struct { u32 bytes; } a_blob;
typedef struct { u32 mask; u32 t[RSX_BE_MAX_TEXTURES]; rsx_be_sampler_desc s[RSX_BE_MAX_TEXTURES]; } a_tex;
typedef struct { u32 topology, vertex_count, stride, index_count, vbytes, ibytes, has_idx, staged; } a_draw;
typedef struct { u32 handle, flags, x, y, w, h; float f[4]; u32 stencil; } a_clear;

#define ARGS(r, T) ((T*)((u8*)(r) + sizeof(bq_rec)))

static const u8* s_exec_stage;        /* executor: the last BQ_STAGE's bytes */

static void bq_run(const bq_rec* r)
{
    switch (r->op) {
    case BQ_BIND_TARGETS: { const a_targets* a = ARGS(r, a_targets); BE->bind_targets(U, a->s, a->n, a->depth); } break;
    case BQ_BIND_PIPELINE: BE->bind_pipeline(U, ARGS(r, a_u4)->a); break;
    case BQ_BIND_VS: { const a_blob* a = ARGS(r, a_blob); BE->bind_vs_constants(U, (const u8*)a + 16, a->bytes); } break;
    case BQ_BIND_PS: { const a_blob* a = ARGS(r, a_blob); BE->bind_ps_constants(U, (const u8*)a + 16, a->bytes); } break;
    case BQ_BIND_TEX: { const a_tex* a = ARGS(r, a_tex); BE->bind_textures(U, a->t, a->s, a->mask); } break;
    case BQ_BIND_VTEX: { const a_tex* a = ARGS(r, a_tex); BE->bind_vertex_textures(U, a->t, a->s, a->mask); } break;
    case BQ_VIEWPORT: { const a_f4* a = ARGS(r, a_f4); BE->set_viewport(U, a->a, a->b, a->c, a->d); } break;
    case BQ_SCISSOR: { const a_u4* a = ARGS(r, a_u4); BE->set_scissor(U, a->a, a->b, a->c, a->d); } break;
    case BQ_STENCIL_REF: BE->set_stencil_ref(U, ARGS(r, a_u4)->a); break;
    case BQ_DEPTH_BOUNDS: { const a_f4* a = ARGS(r, a_f4); BE->set_depth_bounds(U, a->a, a->b); } break;
    case BQ_BLEND_CONST: BE->set_blend_constants(U, &ARGS(r, a_f4)->a); break;
    case BQ_DEPTH_BIAS: { const a_f4* a = ARGS(r, a_f4); u32 bits; memcpy(&bits, &a->c, 4); BE->set_depth_bias(U, a->a, a->b, bits); } break;
    case BQ_SAMPLE_GRID: { const a_u4* a = ARGS(r, a_u4); BE->set_sample_grid(U, a->a, a->b, a->c); } break;
    case BQ_FORCED_SAMPLES: BE->set_forced_samples(U, ARGS(r, a_u4)->a); break;
    case BQ_FORCED_SWITCH: BE->forced_samples_switch(U, ARGS(r, a_u4)->a); break;
    case BQ_GEO_UNTAG: BE->geometry_tag(U, 0); break;
    case BQ_DRAW: {
        const a_draw* a = ARGS(r, a_draw);
        const u8* inl = (const u8*)a + sizeof *a;
        const u8* i = inl + BQ_ALIGN(a->vbytes);
        const u8* v = a->staged ? s_exec_stage : inl;
        BE->draw(U, (rsx_topology)a->topology, v, a->vertex_count, a->stride,
                 a->has_idx ? (const u32*)i : NULL, a->index_count);
    } break;
    case BQ_CLEAR_COLOR: { const a_clear* a = ARGS(r, a_clear); BE->clear_color(U, a->handle, a->f); } break;
    case BQ_CLEAR_DS: { const a_clear* a = ARGS(r, a_clear); BE->clear_depth_stencil(U, a->handle, a->flags, a->f[0], (u8)a->stencil); } break;
    case BQ_CLEAR_COLOR_RECT: { const a_clear* a = ARGS(r, a_clear); BE->clear_color_rect(U, a->handle, a->f, a->x, a->y, a->w, a->h); } break;
    case BQ_CLEAR_DS_RECT: { const a_clear* a = ARGS(r, a_clear); BE->clear_depth_stencil_rect(U, a->handle, a->flags, a->f[0], (u8)a->stencil, a->x, a->y, a->w, a->h); } break;
    case BQ_TEX_RELEASE: BE->texture_release(U, ARGS(r, a_u4)->a); break;
    case BQ_COLOR_RELEASE: BE->color_target_release(U, ARGS(r, a_u4)->a); break;
    case BQ_DEPTH_RELEASE: BE->depth_target_release(U, ARGS(r, a_u4)->a); break;
    case BQ_PIPE_RELEASE: BE->pipeline_release(U, ARGS(r, a_u4)->a); break;
    default: break;
    }
}

#ifdef _WIN32
static DWORD WINAPI bq_thread(LPVOID arg)
#else
static void* bq_thread(void* arg)
#endif
{
    (void)arg;
#ifdef _WIN32
    {   /* named for per-thread CPU tables */
        typedef HRESULT (WINAPI *set_desc_fn)(HANDLE, PCWSTR);
        set_desc_fn f = (set_desc_fn)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadDescription");
        if (f) f(GetCurrentThread(), L"rsx backend");
    }
#endif
    for (;;) {
        u64 tail = q.done;
        if (tail == ld(&q.head)) {
            int spun = 0;
            for (; spun < 2000 && tail == ld(&q.head); spun++) bq_pause();
            if (tail == ld(&q.head)) {
                __atomic_store_n(&q.sleeping, 1, __ATOMIC_SEQ_CST);
                if (tail == ld(&q.head)) bq_event_wait(q.ev_work);
                __atomic_store_n(&q.sleeping, 0, __ATOMIC_SEQ_CST);
                continue;
            }
        }
        const u64 t0 = q.stats ? bq_now_us() : 0;
        int stop = 0;
        const u64 head = ld(&q.head);
        while (tail != head) {
            const bq_rec* r = (const bq_rec*)(q.ring + (tail & (q.size - 1u)));
            if (r->op == BQ_STOP) stop = 1;
            else if (r->op == BQ_STAGE) { s_exec_stage = (const u8*)r + sizeof(bq_rec); st(&q.hold, tail); }
            else if (r->op != BQ_PAD) bq_run(r);
            if (r->op == BQ_DRAW) st(&q.hold, BQ_NO_HOLD);
            tail += r->bytes;
            /* `done` last: a producer that sees it equal to head finds the
             * executor at rest, with nothing more to store. */
            const u64 hold = ld(&q.hold);
            st(&q.tail, hold == BQ_NO_HOLD ? tail : hold);
            st(&q.done, tail);
        }
        if (q.stats) q.busy_us += bq_now_us() - t0;
        if (tail == ld(&q.head) && __atomic_load_n(&q.drain_waiting, __ATOMIC_SEQ_CST))
            bq_event_set(q.ev_empty);
        if (stop) break;
    }
    return 0;
}

static void memo_drop(u32 h);
static void memo_drop_owned(u32 depth);

/* ---- producer helpers ---------------------------------------------------- */
/* A call the caller runs itself: after everything queued. */
static void bq_sync(u32 op)
{
    q.n[op]++;
    if (q.mode == 1) {
        bq_publish();
        if (ld(&q.done) != q.head) { q.waits[op]++; q.waits_total++; bq_wait_empty(); }
    } else if (q.queued_since_sync) {
        q.waits[op]++; q.waits_total++;
    }
    q.queued_since_sync = 0;
}

/* Late mode, between draws: open while at most gate_max workers are busy. Closing waits
 * for the ring, so a call run on the caller still follows everything queued. */
static void bq_gate_eval(void)
{
    if (!q.gated || q.stage_ptr || q.be_room) return;
    const int want = s_gate_busy && *s_gate_busy <= q.gate_max;
    if (want == q.open) return;
    if (!want) bq_wait_empty();
    q.open = want;
    q.gate_flips++;
}

/* A queued call: NULL when the caller must run it itself (count mode, gate closed). */
static bq_rec* bq_async(u32 op, u32 arg_bytes)
{
    q.n[op]++;
    if (q.mode == 1 && !q.open) return NULL;
    if (q.mode != 1) { q.queued_since_sync++; return NULL; }
    return bq_reserve(op, BQ_ALIGN((u32)sizeof(bq_rec) + arg_bytes));
}

#define Q1(op, T, fill, direct) do { \
        bq_rec* r_ = bq_async(op, (u32)sizeof(T)); \
        if (!r_) { direct; return; } \
        T* a = ARGS(r_, T); fill; bq_commit(r_); \
    } while (0)

static void w_bind_targets(void* u, const u32* s, u32 n, u32 depth)
{
    (void)u;
    Q1(BQ_BIND_TARGETS, a_targets,
       { a->n = n > RSX_BE_MAX_COLOR_TARGETS ? RSX_BE_MAX_COLOR_TARGETS : n; a->depth = depth;
         memcpy(a->s, s, a->n * sizeof(u32)); },
       BE->bind_targets(U, s, n, depth));
}
static void w_bind_pipeline(void* u, u32 p)
{ (void)u; Q1(BQ_BIND_PIPELINE, a_u4, a->a = p, BE->bind_pipeline(U, p)); }

static void w_blob(u32 op, const void* data, u32 bytes)
{
    bq_rec* r = bq_async(op, 16u + bytes);
    if (!r) {
        if (op == BQ_BIND_VS) BE->bind_vs_constants(U, data, bytes);
        else                  BE->bind_ps_constants(U, data, bytes);
        return;
    }
    a_blob* a = ARGS(r, a_blob);
    a->bytes = bytes;
    memcpy((u8*)a + 16, data, bytes);
    bq_commit(r);
}
static void w_bind_vs(void* u, const void* d, u32 b) { (void)u; w_blob(BQ_BIND_VS, d, b); }
static void w_bind_ps(void* u, const void* d, u32 b) { (void)u; w_blob(BQ_BIND_PS, d, b); }

static void w_bind_tex(void* u, const u32* t, const rsx_be_sampler_desc* s, u32 mask)
{
    (void)u;
    Q1(BQ_BIND_TEX, a_tex,
       { a->mask = mask; memcpy(a->t, t, sizeof a->t); memcpy(a->s, s, sizeof a->s); },
       BE->bind_textures(U, t, s, mask));
}
static void w_bind_vtex(void* u, const u32* t, const rsx_be_sampler_desc* s, u32 mask)
{
    (void)u;
    Q1(BQ_BIND_VTEX, a_tex,
       { a->mask = mask; memset(a->t, 0, sizeof a->t); memset(a->s, 0, sizeof a->s);
         memcpy(a->t, t, RSX_BE_MAX_VERTEX_TEXTURES * sizeof(u32));
         memcpy(a->s, s, RSX_BE_MAX_VERTEX_TEXTURES * sizeof *s); },
       BE->bind_vertex_textures(U, t, s, mask));
}
static void w_viewport(void* u, float x, float y, float w, float h)
{ (void)u; Q1(BQ_VIEWPORT, a_f4, { a->a = x; a->b = y; a->c = w; a->d = h; }, BE->set_viewport(U, x, y, w, h)); }
static void w_scissor(void* u, u32 x, u32 y, u32 w, u32 h)
{ (void)u; Q1(BQ_SCISSOR, a_u4, { a->a = x; a->b = y; a->c = w; a->d = h; }, BE->set_scissor(U, x, y, w, h)); }
static void w_stencil_ref(void* u, u32 ref)
{ (void)u; Q1(BQ_STENCIL_REF, a_u4, a->a = ref, BE->set_stencil_ref(U, ref)); }
static void w_depth_bounds(void* u, float lo, float hi)
{ (void)u; Q1(BQ_DEPTH_BOUNDS, a_f4, { a->a = lo; a->b = hi; }, BE->set_depth_bounds(U, lo, hi)); }
static void w_blend_const(void* u, const float k[4])
{ (void)u; Q1(BQ_BLEND_CONST, a_f4, memcpy(a, k, 16), BE->set_blend_constants(U, k)); }
static void w_depth_bias(void* u, float slope, float units, u32 bits)
{ (void)u; Q1(BQ_DEPTH_BIAS, a_f4, { a->a = slope; a->b = units; memcpy(&a->c, &bits, 4); }, BE->set_depth_bias(U, slope, units, bits)); }
static void w_sample_grid(void* u, u32 sx, u32 sy, u32 ctl)
{ (void)u; Q1(BQ_SAMPLE_GRID, a_u4, { a->a = sx; a->b = sy; a->c = ctl; }, BE->set_sample_grid(U, sx, sy, ctl)); }
static void w_forced_samples(void* u, u32 n)
{ (void)u; Q1(BQ_FORCED_SAMPLES, a_u4, a->a = n, BE->set_forced_samples(U, n)); }
/* Queued like the draws around it: the switch comes after the frame's last draw and present. */
static void w_forced_switch(void* u, u32 n)
{ (void)u; Q1(BQ_FORCED_SWITCH, a_u4, a->a = n, BE->forced_samples_switch(U, n)); }

static int w_geometry_tag(void* u, u64 tag)
{
    (void)u;
    if (!tag) {
        q.resident = 0;
        bq_rec* r = bq_async(BQ_GEO_UNTAG, 0);
        if (!r) return BE->geometry_tag(U, 0);
        bq_commit(r);
        return 0;
    }
    bq_sync(BQ_S_GEO_TAG);
    q.resident = BE->geometry_tag(U, tag);
    return q.resident;
}

/* rsx_draw_backend.vertex_stage: room in the ring for the next shader-fetch
 * draw's bytes, so the engine builds them where the executor reads them. The
 * room stays the engine's until that draw, a later vertex_stage, or (when the
 * ring fills first) until the queue copies it aside. */
static void* w_vertex_stage(void* u, u32 bytes)
{
    (void)u;
    q.stage_ptr = NULL;
    q.stage_spilled = 0;
    const u64 total = sizeof(bq_rec) + BQ_ALIGN((u64)bytes) + 16u;
    if (q.mode == 1 && !q.open) {     /* the ring is empty: the backend's own room, as without a queue */
        void* p = BE->vertex_stage ? BE->vertex_stage(U, bytes) : NULL;
        q.be_room = p != NULL;
        return p;
    }
    if (q.mode != 1 || !bytes || total > q.size / 4u) return NULL;
    bq_rec* r = bq_reserve(BQ_STAGE, (u32)BQ_ALIGN(total));
    q.wr += r->bytes;
    q.bytes += sizeof(bq_rec);
    q.stage_ptr = (const u8*)r + sizeof(bq_rec);
    q.stage_bytes = bytes;
    return (void*)q.stage_ptr;
}

static void w_draw_1(rsx_topology topology, const void* vertices, u32 vertex_count,
                     u32 stride, const u32* indices, u32 index_count)
{
    /* A resident draw's arrays are not read (geometry_tag's contract). */
    const int resident = q.resident;
    q.resident = 0;
    if (q.mode == 1 && !q.open) {
        q.n[BQ_DRAW]++; q.direct_draws++;
        q.stage_ptr = NULL; q.be_room = 0;
        BE->draw(U, topology, vertices, vertex_count, stride, indices, index_count);
        return;
    }
    int staged = !resident && !stride && vertices && vertices == q.stage_ptr && vertex_count == q.stage_bytes;
    if (staged) {
        const u64 ib = indices ? (u64)index_count * 4u : 0;
        const u64 total = sizeof(bq_rec) + sizeof(a_draw) + BQ_ALIGN(ib) + 16u;
        if (total > q.size / 4u) {
            bq_sync(BQ_S_BIG_DRAW);     /* the staged bytes are still in the ring */
            q.stage_ptr = NULL;
            BE->draw(U, topology, vertices, vertex_count, stride, indices, index_count);
            return;
        }
        /* The reserve may take the room back (stage_spilled): the record is
         * then left unwritten and the draw goes the ordinary way below. */
        bq_rec* r = q.stage_spilled ? NULL : bq_reserve(BQ_DRAW, (u32)BQ_ALIGN(total));
        if (!q.stage_spilled) {
            q.n[BQ_DRAW]++;
            q.staged++;
            a_draw* a = ARGS(r, a_draw);
            a->topology = (u32)topology; a->vertex_count = vertex_count; a->stride = 0;
            a->index_count = index_count; a->vbytes = 0; a->ibytes = (u32)ib;
            a->has_idx = indices != NULL; a->staged = 1;
            if (ib) memcpy((u8*)a + sizeof *a, indices, (size_t)ib);
            q.stage_ptr = NULL;
            bq_commit(r);
            return;
        }
        vertices = q.spill;
        q.stage_spilled = 0;
        if (!vertices) { q.stage_ptr = NULL; return; }
    }
    q.stage_ptr = NULL;
    const u64 vb = (resident || !vertices) ? 0 : stride ? (u64)vertex_count * stride : vertex_count;
    const u64 ib = (resident || !indices) ? 0 : (u64)index_count * 4u;
    const u64 total = sizeof(bq_rec) + sizeof(a_draw) + BQ_ALIGN(vb) + BQ_ALIGN(ib) + 16u;
    if (q.mode != 1 || total > q.size / 4u) {
        if (q.mode == 1) bq_sync(BQ_S_BIG_DRAW); else { q.n[BQ_DRAW]++; q.queued_since_sync++; q.bytes += total; }
        BE->draw(U, topology, vertices, vertex_count, stride, indices, index_count);
        return;
    }
    q.n[BQ_DRAW]++;
    bq_rec* r = bq_reserve(BQ_DRAW, (u32)BQ_ALIGN(total));
    a_draw* a = ARGS(r, a_draw);
    a->topology = (u32)topology; a->vertex_count = vertex_count; a->stride = stride;
    a->index_count = index_count; a->vbytes = (u32)vb; a->ibytes = (u32)ib;
    a->has_idx = indices != NULL; a->staged = 0;
    u8* v = (u8*)a + sizeof *a;
    if (vb) memcpy(v, vertices, (size_t)vb);
    if (ib) memcpy(v + BQ_ALIGN(vb), indices, (size_t)ib);
    bq_commit(r);
}
static void w_draw(void* u, rsx_topology topology, const void* vertices, u32 vertex_count,
                   u32 stride, const u32* indices, u32 index_count)
{
    (void)u;
    w_draw_1(topology, vertices, vertex_count, stride, indices, index_count);
    bq_gate_eval();
}

static void w_clear_color(void* u, u32 s, const float rgba[4])
{ (void)u; Q1(BQ_CLEAR_COLOR, a_clear, { a->handle = s; memcpy(a->f, rgba, 16); }, BE->clear_color(U, s, rgba)); }
static void w_clear_ds(void* u, u32 d, u32 flags, float z, u8 stencil)
{ (void)u; Q1(BQ_CLEAR_DS, a_clear, { a->handle = d; a->flags = flags; a->f[0] = z; a->stencil = stencil; }, BE->clear_depth_stencil(U, d, flags, z, stencil)); }
static void w_clear_color_rect(void* u, u32 s, const float rgba[4], u32 x, u32 y, u32 w, u32 h)
{
    (void)u;
    Q1(BQ_CLEAR_COLOR_RECT, a_clear,
       { a->handle = s; memcpy(a->f, rgba, 16); a->x = x; a->y = y; a->w = w; a->h = h; },
       BE->clear_color_rect(U, s, rgba, x, y, w, h));
}
static void w_clear_ds_rect(void* u, u32 d, u32 flags, float z, u8 stencil, u32 x, u32 y, u32 w, u32 h)
{
    (void)u;
    Q1(BQ_CLEAR_DS_RECT, a_clear,
       { a->handle = d; a->flags = flags; a->f[0] = z; a->stencil = stencil; a->x = x; a->y = y; a->w = w; a->h = h; },
       BE->clear_depth_stencil_rect(U, d, flags, z, stencil, x, y, w, h));
}
static void w_tex_release(void* u, u32 h)   { (void)u; memo_drop(h); Q1(BQ_TEX_RELEASE, a_u4, a->a = h, BE->texture_release(U, h)); }
static void w_color_release(void* u, u32 h) { (void)u; memo_drop(h); Q1(BQ_COLOR_RELEASE, a_u4, a->a = h, BE->color_target_release(U, h)); }
static void w_depth_release(void* u, u32 h) { (void)u; memo_drop_owned(h); memo_drop(h); Q1(BQ_DEPTH_RELEASE, a_u4, a->a = h, BE->depth_target_release(U, h)); }
static void w_pipe_release(void* u, u32 h)  { (void)u; Q1(BQ_PIPE_RELEASE, a_u4, a->a = h, BE->pipeline_release(U, h)); }

/* ---- view memo -------------------------------------------------------------
 * surface_view and srgb_view are asked on most draws and return a handle, so
 * they would wait for the ring every time. Their answer holds until the object
 * it was made from is released (the backend releases a view with its base), so
 * the answers are kept here and dropped when the base goes: on its release,
 * and for a base that depth_as_color or depth_snapshot returned, on the next
 * such call for that depth or the depth's release, which may free it. A zero
 * from surface_view is not kept. */
#define BQ_MEMO 4096u
#define BQ_DOWN 64u
typedef struct { u32 kind, a, b, c, result, root; } bq_view;   /* kind 0 free, 1 surface_view, 2 srgb_view */
static bq_view s_memo[BQ_MEMO];
static struct { u32 handle, depth; } s_down[BQ_DOWN];          /* handles a depth target owns */

static u32 memo_slot(u32 kind, u32 a, u32 b, u32 c)
{
    return (kind * 0x9E3779B1u ^ a * 0x85EBCA6Bu ^ b * 0xC2B2AE35u ^ c * 0x27D4EB2Fu) >> 20;
}
static bq_view* memo_find(u32 kind, u32 a, u32 b, u32 c)
{
    u32 i = memo_slot(kind, a, b, c);
    for (u32 n = 0; n < 8u; n++, i = (i + 1u) & (BQ_MEMO - 1u)) {
        bq_view* v = &s_memo[i];
        if (v->kind == kind && v->a == a && v->b == b && v->c == c) return v;
    }
    return NULL;
}
static void memo_put(u32 kind, u32 a, u32 b, u32 c, u32 result, u32 root)
{
    u32 i = memo_slot(kind, a, b, c);
    bq_view* v = &s_memo[i];                       /* all eight taken: the first goes */
    for (u32 n = 0; n < 8u; n++, i = (i + 1u) & (BQ_MEMO - 1u))
        if (!s_memo[i].kind) { v = &s_memo[i]; break; }
    v->kind = kind; v->a = a; v->b = b; v->c = c; v->result = result; v->root = root;
}
/* `h` is gone or is a new object: nothing made from it or naming it stays. */
static void memo_drop(u32 h)
{
    if (!h) return;
    for (u32 i = 0; i < BQ_MEMO; i++)
        if (s_memo[i].kind && (s_memo[i].root == h || s_memo[i].a == h || s_memo[i].result == h))
            s_memo[i].kind = 0;
}
static void memo_drop_owned(u32 depth)
{
    for (u32 i = 0; i < BQ_DOWN; i++)
        if (s_down[i].handle && s_down[i].depth == depth) { memo_drop(s_down[i].handle); s_down[i].handle = 0; }
}
static void memo_own(u32 depth, u32 handle)
{
    if (!handle) return;
    memo_drop(handle);
    u32 at = 0;
    for (u32 i = 0; i < BQ_DOWN; i++) {
        if (s_down[i].handle == handle) { at = i; break; }
        if (!s_down[i].handle) at = i;
    }
    if (s_down[at].handle && s_down[at].handle != handle) memset(s_memo, 0, sizeof s_memo);   /* table full */
    s_down[at].handle = handle; s_down[at].depth = depth;
}
static void memo_clear(void) { memset(s_memo, 0, sizeof s_memo); memset(s_down, 0, sizeof s_down); }

/* ---- calls the caller runs after the ring is empty ----------------------- */
static void bq_report(void);

static int w_init(void* u, u32 w, u32 h) { (void)u; memo_clear(); bq_sync(BQ_S_INIT); return BE->init(U, w, h); }
static void w_shutdown(void* u) { (void)u; memo_clear(); bq_sync(BQ_S_SHUTDOWN); BE->shutdown(U); }
static void w_submit(void* u, u32 reason) { (void)u; bq_sync(BQ_S_SUBMIT); BE->submit_and_wait(U, reason); }
static u32 w_tex_create(void* u, rsx_be_format f, u32 w, u32 h, u32 mips, u32 faces, u32 remap, u32 rf)
{ (void)u; bq_sync(BQ_S_TEX_CREATE); const u32 r_ = BE->texture_create(U, f, w, h, mips, faces, remap, rf); memo_drop(r_); return r_; }
static void w_tex_upload(void* u, u32 t, u32 face, u32 mip, u32 w, u32 h, const void* src, u32 rb, u32 rows)
{ (void)u; bq_sync(BQ_S_TEX_UPLOAD); BE->texture_upload(U, t, face, mip, w, h, src, rb, rows); }
static u32 w_color_create(void* u, rsx_be_format f, u32 w, u32 h, const void* seed, u32 rb)
{ (void)u; bq_sync(BQ_S_COLOR_CREATE); const u32 r_ = BE->color_target_create(U, f, w, h, seed, rb); memo_drop(r_); return r_; }
static void w_color_write(void* u, u32 s, u32 x, u32 y, u32 w, u32 h, const void* rows, u32 rb)
{ (void)u; bq_sync(BQ_S_COLOR_WRITE); BE->color_target_write(U, s, x, y, w, h, rows, rb); }
static u32 w_surface_view(void* u, u32 s, u32 remap, u32 fmt)
{
    (void)u;
    const bq_view* m = memo_find(1, s, remap, fmt);
    if (m) { q.memo_hits++; return m->result; }
    bq_sync(BQ_S_SURFACE_VIEW);
    const u32 r = BE->surface_view(U, s, remap, fmt);
    if (r) memo_put(1, s, remap, fmt, r, s);
    return r;
}
static u32 w_depth_create(void* u, u32 w, u32 h)
{ (void)u; bq_sync(BQ_S_DEPTH_CREATE); const u32 r_ = BE->depth_target_create(U, w, h); memo_drop(r_); return r_; }
static u32 w_depth_snapshot(void* u, u32 d, u32 w, u32 h)
{ (void)u; memo_drop_owned(d); bq_sync(BQ_S_DEPTH_SNAPSHOT); const u32 r_ = BE->depth_snapshot(U, d, w, h); memo_own(d, r_); return r_; }
static u32 w_pipe_create(void* u, const char* vs, const char* ps, const rsx_be_render_state* rs,
                         const rsx_vertex_layout_plan* layout, u32 stride, rsx_be_format rt, u32 n)
{ (void)u; bq_sync(BQ_S_PIPE_CREATE); return BE->pipeline_create(U, vs, ps, rs, layout, stride, rt, n); }
static void w_present(void* u, u32 s)
{
    (void)u;
    bq_sync(BQ_S_PRESENT);
    BE->present(U, s);
    if (q.stats && ++q.frames % 300u == 0u) bq_report();
}
static void w_readback(void* u, u32 s, u32 x, u32 y, u32 w, u32 h, void* out, u32 pitch)
{ (void)u; bq_sync(BQ_S_READBACK); BE->readback(U, s, x, y, w, h, out, pitch); }
static int w_depth_readback(void* u, u32 d, u32 x, u32 y, u32 w, u32 h, float* out, u32 pitch)
{ (void)u; bq_sync(BQ_S_DEPTH_READBACK); return BE->depth_readback(U, d, x, y, w, h, out, pitch); }
static u32 w_color_snapshot(void* u, u32 s)
{ (void)u; bq_sync(BQ_S_COLOR_SNAPSHOT); const u32 r_ = BE->color_snapshot(U, s); memo_drop(r_); return r_; }
static int w_tex_copy_target(void* u, u32 t, u32 mip, u32 s, u32 w, u32 h)
{ (void)u; bq_sync(BQ_S_TEX_COPY_TARGET); return BE->texture_copy_target(U, t, mip, s, w, h); }
static u32 w_srgb_view(void* u, u32 h)
{
    (void)u;
    const bq_view* m = memo_find(2, h, 0, 0);
    if (m) { q.memo_hits++; return m->result; }
    bq_sync(BQ_S_SRGB_VIEW);
    const u32 r = BE->srgb_view(U, h);
    /* of a surface_view's answer: gone with that view's base */
    u32 root = h;
    for (u32 i = 0; i < BQ_MEMO; i++)
        if (s_memo[i].kind == 1 && s_memo[i].result == h) { root = s_memo[i].root; break; }
    memo_put(2, h, 0, 0, r, root);
    return r;
}
static u32 w_tex_create_3d(void* u, rsx_be_format f, u32 w, u32 h, u32 d, u32 mips, u32 remap, u32 rf)
{ (void)u; bq_sync(BQ_S_TEX_CREATE_3D); const u32 r_ = BE->texture_create_3d(U, f, w, h, d, mips, remap, rf); memo_drop(r_); return r_; }
static void w_tex_upload_3d(void* u, u32 t, u32 z, u32 mip, u32 w, u32 h, const void* src, u32 rb)
{ (void)u; bq_sync(BQ_S_TEX_UPLOAD_3D); BE->texture_upload_3d(U, t, z, mip, w, h, src, rb); }
static u32 w_depth_as_color(void* u, u32 d, u32 w, u32 h, u32 fmt)
{ (void)u; memo_drop_owned(d); bq_sync(BQ_S_DEPTH_AS_COLOR); const u32 r_ = BE->depth_as_color(U, d, w, h, fmt); memo_own(d, r_); return r_; }
static void w_frame_stats(void* u, rsx_be_frame_stats* out)
{ (void)u; bq_sync(BQ_S_FRAME_STATS); BE->frame_stats(U, out); }
static u32 w_readback_begin(void* u, u32 s, u32 x, u32 y, u32 w, u32 h)
{ (void)u; bq_sync(BQ_S_READBACK_BEGIN); return BE->readback_begin(U, s, x, y, w, h); }

/* Straight through: any thread, no ordering against the ring. */
static int w_readback_wait(void* u, u32 t, void* out, u32 pitch) { (void)u; return BE->readback_wait(U, t, out, pitch); }
static int w_multisample(void* u) { (void)u; return BE->multisample_targets(U); }
static int w_shader_fetch(void* u) { (void)u; return BE->shader_fetch(U); }
static int w_forced_ok(void* u, u32 n) { (void)u; return BE->forced_samples_ok(U, n); }

static void bq_report(void)
{
    const double f = 300.0;
    u64 queued = 0, sync = 0, waits = 0;
    for (u32 i = BQ_BIND_TARGETS; i < BQ_S_INIT; i++) queued += q.n[i];
    for (u32 i = BQ_S_INIT; i < BQ_N; i++) { sync += q.n[i]; waits += q.waits[i]; }
    const u64 busy = __atomic_exchange_n(&q.busy_us, 0, __ATOMIC_RELAXED);
    fprintf(stderr, "[be-queue] per frame: draws %.0f, queued calls %.0f (%.0f KB), caller-run %.1f of which waited %.1f"
            " (%.2f ms), view memo hits %.0f, ring full %.2f, executor busy %.2f ms, staged draws %.0f (taken back %.2f) |",
            (double)q.n[BQ_DRAW] / f, (double)queued / f, (double)q.bytes / 1024.0 / f, (double)sync / f,
            (double)waits / f, (double)q.wait_us / 1000.0 / f, (double)q.memo_hits / f, (double)q.full_waits / f, (double)busy / 1000.0 / f,
            (double)q.staged / f, (double)q.stage_spills / f);
    if (q.gated) fprintf(stderr, " late: direct draws %.0f, gate flips %.1f |", (double)q.direct_draws / f, (double)q.gate_flips / f);
    q.direct_draws = q.gate_flips = 0;
    for (u32 i = BQ_S_INIT; i < BQ_N; i++)
        if (q.n[i]) fprintf(stderr, " %s %.1f/%.1f", s_op_name[i] + 2, (double)q.n[i] / f, (double)q.waits[i] / f);
    fputc('\n', stderr);
    memset(q.n, 0, sizeof q.n); memset(q.waits, 0, sizeof q.waits);
    q.wait_us = q.full_waits = q.bytes = q.memo_hits = q.staged = q.stage_spills = 0;
}

/* ---- public -------------------------------------------------------------- */
static void bq_stop(void)
{
    if (q.thread_up) {
        bq_rec* r = bq_reserve(BQ_STOP, 16u);
        q.wr += r->bytes;
        bq_publish();
#ifdef _WIN32
        WaitForSingleObject(q.thread, INFINITE);
        CloseHandle(q.thread);
#else
        pthread_join(q.thread, NULL);
#endif
    }
    bq_event_free(q.ev_work); bq_event_free(q.ev_empty);
    free(q.ring); free(q.spill);
    memset(&q, 0, sizeof q);
}

const rsx_draw_backend* rsx_backend_queue_wrap(const rsx_draw_backend* inner)
{
    if (q.in) bq_stop();
    if (!inner) return NULL;
    const char* e = getenv("RSX_BE_QUEUE");
    const int late = e && !strcmp(e, "late");
    const int mode = !e || !*e || *e == '0' ? 0 : !strcmp(e, "count") ? 2 : 1;
    if (!mode) return inner;
    memset(&q, 0, sizeof q);
    memo_clear();
    { const char* s = getenv("RSX_BE_QUEUE_STATS"); q.stats = (s && *s == '1') || mode == 2; }
    q.in = inner;
    q.mode = mode;
    q.hold = BQ_NO_HOLD;
    q.gated = late; q.open = !late;
    { const char* g = getenv("RSX_BE_QUEUE_GATE"); q.gate_max = g && *g ? atol(g) : 1; }
    if (mode == 1) {
        const char* m = getenv("RSX_BE_QUEUE_MB");
        u64 mb = m && atoi(m) > 0 ? (u64)atoi(m) : 16u;
        if (mb > 1024u) mb = 1024u;
        q.size = 1u << 20;
        while (q.size < mb << 20) q.size <<= 1;
        q.ring = (u8*)malloc((size_t)q.size);
        q.ev_work = bq_event_new(); q.ev_empty = bq_event_new();
        if (q.ring && q.ev_work && q.ev_empty) {
#ifdef _WIN32
            q.thread = CreateThread(NULL, 0, bq_thread, NULL, 0, NULL);
            q.thread_up = q.thread != NULL;
#else
            q.thread_up = pthread_create(&q.thread, NULL, bq_thread, NULL) == 0;
#endif
        }
        if (!q.thread_up) {
            fprintf(stderr, "[be-queue] no executor thread: backend calls stay on the engine's thread\n");
            bq_stop();
            return inner;
        }
    }
    rsx_draw_backend* o = &q.out;
    *o = *inner;                      /* user, texture_upload_ordered */
    /* The backend's own would touch its rings beside the executor. */
    o->vertex_stage = mode == 1 && inner->shader_fetch ? w_vertex_stage : NULL;
    /* Not queued: the engine then hands over whole files through bind_vs_constants. */
    o->update_vs_constants = NULL;
#define W(field, fn) o->field = inner->field ? fn : NULL
    W(init, w_init); W(shutdown, w_shutdown); W(submit_and_wait, w_submit);
    W(texture_create, w_tex_create); W(texture_upload, w_tex_upload); W(texture_release, w_tex_release);
    W(color_target_create, w_color_create); W(color_target_release, w_color_release);
    W(color_target_write, w_color_write); W(surface_view, w_surface_view);
    W(depth_target_create, w_depth_create); W(depth_target_release, w_depth_release);
    W(depth_snapshot, w_depth_snapshot); W(pipeline_create, w_pipe_create); W(pipeline_release, w_pipe_release);
    W(bind_targets, w_bind_targets); W(bind_pipeline, w_bind_pipeline);
    W(bind_vs_constants, w_bind_vs); W(bind_ps_constants, w_bind_ps);
    W(bind_textures, w_bind_tex); W(bind_vertex_textures, w_bind_vtex);
    W(set_viewport, w_viewport); W(set_scissor, w_scissor); W(set_stencil_ref, w_stencil_ref);
    W(set_depth_bounds, w_depth_bounds); W(set_blend_constants, w_blend_const); W(set_depth_bias, w_depth_bias);
    W(draw, w_draw); W(geometry_tag, w_geometry_tag);
    W(clear_color, w_clear_color); W(clear_depth_stencil, w_clear_ds);
    W(present, w_present); W(readback, w_readback); W(depth_readback, w_depth_readback);
    W(color_snapshot, w_color_snapshot); W(texture_copy_target, w_tex_copy_target); W(srgb_view, w_srgb_view);
    W(texture_create_3d, w_tex_create_3d); W(texture_upload_3d, w_tex_upload_3d);
    W(depth_as_color, w_depth_as_color);
    W(clear_color_rect, w_clear_color_rect); W(clear_depth_stencil_rect, w_clear_ds_rect);
    W(frame_stats, w_frame_stats); W(multisample_targets, w_multisample); W(set_sample_grid, w_sample_grid);
    W(set_forced_samples, w_forced_samples);
#ifndef BQ_FORCED_SWITCH_CONTROL    /* control (tests/test_backend_queue.c): the inner hook, unqueued */
    W(forced_samples_switch, w_forced_switch);
#endif
    W(forced_samples_ok, w_forced_ok);
    W(readback_begin, w_readback_begin); W(readback_wait, w_readback_wait); W(shader_fetch, w_shader_fetch);
#undef W
    fprintf(stderr, "[be-queue] %s\n", mode == 1 ? "backend calls on their own thread" : "counting only");
    return o;
}

/* Any thread, beside the engine's caller: it waits for what that caller has
 * published and publishes nothing itself. */
void rsx_backend_queue_drain(void)
{
    if (q.mode == 1) bq_wait_run();
}

unsigned long long rsx_backend_queue_take_backs(void) { return q.spills_total; }

void rsx_backend_queue_gate(const volatile long* busy) { s_gate_busy = busy; }

unsigned long long rsx_backend_queue_waits(void)
{
    const unsigned long long v = q.waits_total;
    q.waits_total = 0;
    return v;
}
