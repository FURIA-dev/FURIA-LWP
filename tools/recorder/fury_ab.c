/*
 * fury_ab - draw a capture with the port's own Vulkan backend
 * (engine/ps3recomp/libs/video/rsx_vulkan_backend.c, unmodified) and dump
 * its colour targets, for a bit-exact A/B against the player
 * (tools/ab_compare.py).
 *
 *   fury_ab <capture.stream> <out dir> [--draws N]
 *
 * Stops after draw N's END (all draws without --draws) and writes, in the
 * player's dump format (u32 w, h, then the rows):
 *   last.rgba     target A of the last draw
 *   tgt<k>.rgba   every live colour target, k = its creation order (the
 *                 player's dumps are keyed by frame.rec id; ab_compare maps)
 *
 * The backend is caught on its way to the engine (-Wl,--wrap=
 * rsx_draw_engine_set_backend) and wrapped to see target creation and
 * binding; every call still goes to it unchanged.
 */
#include "rsx_draw_engine.h"
#include "rsx_vulkan_backend.h"
#include "capture.h"

/* rsx_commands.c's vtable registry, which the engine path never uses. */
static rsx_backend* s_vtable;
void rsx_set_backend(rsx_backend* b) { s_vtable = b; }
rsx_backend* rsx_get_backend(void) { return s_vtable; }

/* ---- the wrapper ------------------------------------------------------- */
#define MAX_TARGETS 256
static rsx_draw_backend s_real, s_wrap;
static struct { u32 handle, w, h, fmt, live; } s_tg[MAX_TARGETS];
static u32 s_ntg, s_bound;

static u32 w_target_create(void* u, rsx_be_format f, u32 w, u32 h, const void* seed, u32 seed_row)
{
    const u32 t = s_real.color_target_create(u, f, w, h, seed, seed_row);
    if (t && s_ntg < MAX_TARGETS) s_tg[s_ntg++] = (typeof(s_tg[0])){ t, w, h, (u32)f, 1 };
    return t;
}
static void w_target_release(void* u, u32 t)
{
    for (u32 i = 0; i < s_ntg; i++) if (s_tg[i].handle == t && s_tg[i].live) s_tg[i].live = 0;
    s_real.color_target_release(u, t);
}
static void w_bind_targets(void* u, const u32* s, u32 n, u32 depth)
{
    s_bound = n ? s[0] : 0;
    s_real.bind_targets(u, s, n, depth);
}

void __real_rsx_draw_engine_set_backend(const rsx_draw_backend* b);
void __wrap_rsx_draw_engine_set_backend(const rsx_draw_backend* b)
{
    if (!b) { __real_rsx_draw_engine_set_backend(NULL); return; }
    s_real = s_wrap = *b;
    s_wrap.color_target_create = w_target_create;
    s_wrap.color_target_release = w_target_release;
    s_wrap.bind_targets = w_bind_targets;
    __real_rsx_draw_engine_set_backend(&s_wrap);
}

static u32 fmt_bytes(u32 f)
{
    switch (f) {
    case RSX_BE_FMT_R8: return 1;
    case RSX_BE_FMT_R8G8: case RSX_BE_FMT_R16: return 2;
    case RSX_BE_FMT_R16G16B16A16F: return 8;
    case RSX_BE_FMT_R32G32B32A32F: return 16;
    default: return 4;
    }
}

static void dump(u32 i, const char* path)
{
    const u32 w = s_tg[i].w, h = s_tg[i].h, pitch = w * fmt_bytes(s_tg[i].fmt);
    u8* px = malloc((size_t)pitch * h);
    s_real.readback(s_real.user, s_tg[i].handle, 0, 0, w, h, px, pitch);
    FILE* f = fopen(path, "wb");
    if (f) { const u32 hd[2] = { w, h }; fwrite(hd, 4, 2, f); fwrite(px, 1, (size_t)pitch * h, f); fclose(f); }
    else perror(path);
    free(px);
}

/* ---- feeding ------------------------------------------------------------ */
static u32 s_last = 0xFFFFFFFFu, s_begun, s_ended;

static int feed(u32 m, u32 v, void* user)
{
    (void)user;
    const u32 r = m & 0x1FFCu;
    if (r == 0x1808u && v) s_begun++;                       /* SET_BEGIN_END begin */
    rsx_draw_engine_method(m, v);
    if (r == 0x1808u && v == 0 && ++s_ended >= s_last) return 1;
    return 0;
}

int main(int argc, char** argv)
{
    if (argc != 3 && !(argc == 5 && !strcmp(argv[3], "--draws"))) {
        fprintf(stderr, "usage: fury_ab <capture.stream> <out dir> [--draws N]\n");
        return 2;
    }
    if (argc == 5) s_last = (u32)atoi(argv[4]);
    capture cap;
    if (capture_open(&cap, argv[1])) return 1;

    /* The engine path with the guest's programs, as the port runs the game
     * (port/main.cpp's defaults; batched draws gate the 2x1 MSAA path).
     * Write Color Buffers stays off, unlike the port: it would write this
     * frame's targets into the capture's memory, so targets created later
     * would be seeded from them instead of from the capture, as fury_record
     * seeds them (it has no readback).
     * The engine switches the port turns on by default (port/main.cpp, 11-26):
     * the pipeline memo and its grouped keys, constant files handed over by
     * changed blocks, and the run hold (inert here: it only touches
     * rsx_draw_engine_method_run, which this tool does not call).
     * Async pipelines (PS3RECOMP_VK_ASYNC_PIPELINES) stay off: they skip draws
     * while a pipeline builds.
     * No shader or pipeline cache or list is written: the three paths are
     * cleared ("VAR=" removes the variable), and unset the backend keeps
     * them in memory only. */
    _putenv("PS3RECOMP_VK_GUEST_PROGRAMS=1");
    _putenv("PS3RECOMP_RSX_ENGINE=dispatch");
    if (!getenv("VK_DRAW_BATCH")) _putenv("VK_DRAW_BATCH=1");
    if (!getenv("PS3RECOMP_ENG_WRITE_COLOR")) _putenv("PS3RECOMP_ENG_WRITE_COLOR=0");
    if (!getenv("RSX_ENGINE_PIPE_MEMO")) _putenv("RSX_ENGINE_PIPE_MEMO=1");
    if (!getenv("RSX_ENGINE_PM_GROUPS")) _putenv("RSX_ENGINE_PM_GROUPS=1");
    if (!getenv("RSX_ENGINE_VS_DIRTY")) _putenv("RSX_ENGINE_VS_DIRTY=1");
    if (!getenv("RSX_ENGINE_RUN_HOLD")) _putenv("RSX_ENGINE_RUN_HOLD=1");
    _putenv("PS3RECOMP_VK_ASYNC_PIPELINES=");
    _putenv("PS3RECOMP_SPIRV_CACHE=");
    _putenv("PS3RECOMP_VK_PIPELINE_CACHE=");
    _putenv("PS3RECOMP_VK_PIPELINE_LIST=");
    rsx_draw_engine_set_guest_memory(guest_ptr, NULL);
    if (rsx_vulkan_backend_init(1280, 720, "fury_ab")) return 1;
    if (capture_run(&cap, feed, NULL)) { fprintf(stderr, "%s: short stream\n", argv[1]); return 1; }
    fprintf(stderr, "fury_ab: %u draws, %u colour targets\n", s_ended, s_ntg);

    char path[1024];
    for (u32 i = 0; i < s_ntg; i++) {
        if (!s_tg[i].live) continue;
        snprintf(path, sizeof path, "%s/tgt%u.rgba", argv[2], i);
        dump(i, path);
        if (s_tg[i].handle == s_bound) {
            snprintf(path, sizeof path, "%s/last.rgba", argv[2]);
            dump(i, path);
        }
    }
    rsx_vulkan_backend_shutdown();
    return 0;
}
